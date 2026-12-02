// The check mode of a driver executable (configuration schemas 13.1; slice
// 8a-4, D-210), run in this process through `run_check`: the sanitizer
// builds test it this way, never as a check child (D-203).

#include "scada/driver/check.h"

#include "compile_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/load.h"
#include "scada/test/temp_directory.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigtimedwait is POSIX, declared here
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <system_error>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

namespace fs = std::filesystem;
using test::one_device;
using test::TestProtocol;

constexpr std::string_view ID = std::string_view(
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");

// A child that could not set its limits.
constexpr int CHILD_SETUP_FAILED = 99;

constexpr std::string_view ONE_POINT =
    "          - { name: p, address: { table: holding, register: 1, type: "
    "uint16 } }\n";

// A device whose local time is in a zone no directory holds: one CF-641.
constexpr std::string_view NO_ZONE =
    "        device_time: { zone: local, tz: Nowhere/Zone, trust: synced }\n";

bool takes_drv_test(std::string_view process) noexcept {
    return process == "drv-test";
}

// The expanded file of `yaml` for `process`, as stage 7 writes it: its
// `config_hash` null (13.1).
std::string expanded_text(std::string_view yaml,
                          std::string_view process = "drv-test") {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file) {
        return {};
    }
    file->process = std::string(process);
    file->config_id = std::string(ID);
    file->config_hash.reset();
    // Each output's authority entry is placed, as the writer places it.
    for (conf::OutputAuthority& authority : file->authority) {
        authority.at.file = "drivers/modbus/c1.yaml";
        authority.at.line = 1;
        authority.at.column = 1;
    }
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    EXPECT_TRUE(
        conf::resolve_process_settings(file->process_settings, file->process));
    const Result<std::string> text = conf::write_expanded_config(*file);
    EXPECT_TRUE(text.ok()) << text.status().message();
    return text.ok() ? text.value() : std::string();
}

// The whole of the file at `path`, read by its size (an istreambuf_iterator
// trips GCC's null-dereference warning in the release build).
std::string read_whole(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream file(path, std::ios::binary);
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    return file.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

// What a check gave.
struct Ran {
    int status = -1;
    std::string out;
    std::string err;
};

class CheckMode : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-driver-check-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        dir_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
    }

    // `text` in a file of mode 0400, opened with `flags`.
    Fd input(std::string_view text, int flags = O_RDONLY) {
        const fs::path path = dir_ / ("in" + std::to_string(++files_));
        std::ofstream(path, std::ios::binary) << text;
        ::chmod(path.c_str(), flags == O_RDONLY ? 0400 : 0600);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return Fd(::open(path.c_str(), flags | O_CLOEXEC));
    }

    // The check on `in` with `arguments`; its outputs through files.
    Ran run(int in, const std::vector<std::string_view>& arguments,
            const FrameProtocol& protocol) {
        const fs::path out_path = dir_ / ("out" + std::to_string(++files_));
        const fs::path err_path = dir_ / ("err" + std::to_string(files_));
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd out(
            ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        const Fd err(
            ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)
        Ran ran;
        ran.status = run_check(arguments, protocol, &takes_drv_test,
                               {.input = in,
                                .output = out.get(),
                                .error = err.get()});
        ran.out = slurp(out_path);
        ran.err = slurp(err_path);
        return ran;
    }
    Ran run(int in, const FrameProtocol& protocol = TestProtocol()) {
        return run(in, {"--check"}, protocol);
    }
    Ran run_text(std::string_view text,
                 const FrameProtocol& protocol = TestProtocol()) {
        const Fd in = input(text);
        EXPECT_TRUE(in.valid());
        return run(in.get(), protocol);
    }

    static std::string slurp(const fs::path& path) { return read_whole(path); }

    [[nodiscard]] const fs::path& dir() const { return dir_; }

private:
    std::optional<scada::test::TempDirectory> temp_;
    fs::path dir_;
    int files_ = 0;
};

// The names of the files table the fixture's file has.
std::vector<std::string> files_of(std::string_view text) {
    const Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, &takes_drv_test);
    if (!file.ok()) {
        return {};
    }
    const std::span<const std::string> names =
        file.value().tree.document.files();
    return {names.begin(), names.end()};
}

// The names of the files table of `text`, for any process.
bool takes_any(std::string_view /*process*/) noexcept { return true; }
std::vector<std::string> files_of_any(std::string_view text) {
    const Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, &takes_any);
    if (!file.ok()) {
        return {};
    }
    const std::span<const std::string> names =
        file.value().tree.document.files();
    return {names.begin(), names.end()};
}

TEST_F(CheckMode, AValidFileIsAcceptedWithNoLine) {
    const Ran ran = run_text(expanded_text(one_device(ONE_POINT)));
    EXPECT_EQ(ran.status, CHECK_ACCEPTED) << ran.err;
    EXPECT_EQ(ran.out, "");
    EXPECT_EQ(ran.err, "");
}

// A refusal is exit 1 with its errors in the line form, which scada-conf's
// own parser takes back with their codes and places.
TEST_F(CheckMode, ARefusalIsExitOneInTheLineForm) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const Ran ran = run_text(text);
    ASSERT_EQ(ran.status, CHECK_REFUSED) << ran.err;
    const std::vector<std::string> files = files_of(text);
    const conf::CheckParse parsed =
        conf::parse_check_output(ran.out, ran.status, files);
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << ran.out;
    ASSERT_EQ(parsed.output.diagnostics.size(), 1U);
    const conf::Diagnostic& error = parsed.output.diagnostics.front();
    EXPECT_EQ(error.code, FRAMEWORK_REFUSAL_VALUE);
    EXPECT_EQ(error.severity, conf::Severity::ERROR);
    EXPECT_NE(error.message.find("Nowhere/Zone"), std::string::npos);
    EXPECT_FALSE(error.location.file.empty());
}

// The check and the start give the same diagnostics: one compile_file
// (the review of 8a-4).
TEST_F(CheckMode, TheCheckGivesWhatTheStartsCompileGives) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const Ran ran = run_text(text);
    const conf::CheckParse parsed =
        conf::parse_check_output(ran.out, ran.status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason;
    Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, &takes_drv_test);
    ASSERT_TRUE(file.ok());
    const TestProtocol protocol;
    const DirectoryZones zones{std::string(zone_directory())};
    const FileCompile start = compile_file(
        std::make_unique<conf::ExpandedConfig>(std::move(file.value())),
        protocol, zones);
    ASSERT_EQ(start.report.errors.size(), parsed.output.diagnostics.size());
    for (std::size_t index = 0; index < start.report.errors.size(); ++index) {
        EXPECT_EQ(start.report.errors[index].code,
                  parsed.output.diagnostics[index].code);
        EXPECT_EQ(start.report.errors[index].location,
                  parsed.output.diagnostics[index].location);
        EXPECT_EQ(start.report.errors[index].message,
                  parsed.output.diagnostics[index].message);
    }
}

// An output only the framework's check of shapes refuses: CF-641 at its
// target, exit 1 (the review of 8a-4, Q3).
TEST_F(CheckMode, AnUnwritableTargetIsCf641AtTheTarget) {
    const std::string text = expanded_text(
        one_device(std::string(ONE_POINT) +
                   "          - { name: level, access: rw, storage: volatile, "
                   "address: { table: holding, register: 2, type: uint16 } "
                   "}\n") +
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d1.level, no_feedback: true }\n");
    EXPECT_EQ(run_text(text).status, CHECK_ACCEPTED);
    const Ran ran = run_text(text, TestProtocol(true));
    ASSERT_EQ(ran.status, CHECK_REFUSED) << ran.err;
    EXPECT_NE(ran.out.find("CF-641\t"), std::string::npos) << ran.out;
    EXPECT_NE(ran.out.find("cannot be written without an encoding"),
              std::string::npos)
        << ran.out;
}

// What the check cannot run on is exit 2, with the reason on the error
// descriptor and nothing on standard output.
TEST_F(CheckMode, WhatItCannotRunOnIsExitTwo) {
    const std::string good = expanded_text(one_device(ONE_POINT));
    {
        // A path: the file comes as descriptor 3 (Q6).
        const Fd in = input(good);
        const Ran ran = run(in.get(), {"--check", "file.json"}, TestProtocol());
        EXPECT_EQ(ran.status, CHECK_NOT_RUN);
        EXPECT_EQ(ran.out, "");
        EXPECT_NE(ran.err.find("descriptor 3"), std::string::npos) << ran.err;
    }
    // Not read-only.
    const Fd writable = input(good, O_RDWR);
    EXPECT_EQ(run(writable.get()).status, CHECK_NOT_RUN);
    // No descriptor.
    EXPECT_EQ(run(-1).status, CHECK_NOT_RUN);
    // A file that does not load.
    const Ran broken = run_text("{\"format\": ");
    EXPECT_EQ(broken.status, CHECK_NOT_RUN);
    EXPECT_NE(broken.err.find("refused"), std::string::npos) << broken.err;
    // Another protocol's file (Q2).
    const Ran other =
        run_text(expanded_text(one_device(ONE_POINT), "drv-other"));
    EXPECT_EQ(other.status, CHECK_NOT_RUN);
    EXPECT_NE(other.err.find("drv-other"), std::string::npos) << other.err;
}

TEST_F(CheckMode, AFifoIsRefused) {
    const fs::path fifo = dir() / "fifo";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd reader(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    ASSERT_TRUE(reader.valid());
    EXPECT_EQ(run(reader.get()).status, CHECK_NOT_RUN);
}

// An output that cannot be written is exit 2: a check must not exit 1 with
// errors nobody read.
TEST_F(CheckMode, AnOutputThatCannotBeWrittenIsExitTwo) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const Fd in = input(text);
    std::array<int, 2> ends{};
    ASSERT_EQ(::pipe(ends.data()), 0);
    ::close(ends[0]);  // no reader: a write fails with EPIPE
    const Fd writer(ends[1]);
    const fs::path err_path = dir() / "err-pipe";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd err(::open(err_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
    // SIGPIPE blocked, as a driver's `main` blocks it (driver.h), so that
    // the write fails with EPIPE; the signal left pending is taken after.
    sigset_t before{};
    ASSERT_EQ(::pthread_sigmask(SIG_SETMASK, nullptr, &before), 0);
    sigset_t pipe_signal{};
    ASSERT_EQ(::sigemptyset(&pipe_signal), 0);
    ASSERT_EQ(::sigaddset(&pipe_signal, SIGPIPE), 0);
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, &pipe_signal, nullptr), 0);
    const std::vector<std::string_view> arguments{"--check"};
    EXPECT_EQ(run_check(arguments, TestProtocol(), &takes_drv_test,
                        {.input = in.get(),
                         .output = writer.get(),
                         .error = err.get()}),
              CHECK_NOT_RUN);
    const timespec now{};
    EXPECT_EQ(::sigtimedwait(&pipe_signal, nullptr, &now), SIGPIPE);
    ASSERT_EQ(::pthread_sigmask(SIG_SETMASK, &before, nullptr), 0);
}

// The start and the check give identical diagnostics, outcome, code, place
// and text, from the one compile_file (the review of 8a-4): on each expanded
// file the corpus pins (the drivers' half of test 21; the trees of test 17
// come with the Modbus driver, whose codes they are) and on refusing
// fixtures of the shared driver framework and of the test protocol.
bool takes_modbus(std::string_view process) noexcept {
    return process == "drv-modbus";
}

std::string pinned_file(const std::string& name) {
    const fs::path path(std::string(SCADA_CONF_CORPUS_DIR) + "/" + name +
                        "/expanded-files/drv-modbus.json");
    return read_whole(path);
}

// What the start's compile gives on `text`, through compile_file.
FileCompile start_compile(std::string_view text,
                          conf::ProcessPredicate accepts,
                          const FrameProtocol& protocol) {
    Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, accepts);
    if (!file.ok()) {
        ADD_FAILURE() << file.status().message();
        return {};
    }
    const DirectoryZones zones{std::string(zone_directory())};
    return compile_file(
        std::make_unique<conf::ExpandedConfig>(std::move(file.value())),
        protocol, zones);
}

::testing::AssertionResult same_diagnostics(const conf::Report& start,
                                            const conf::CheckParse& check) {
    std::vector<const conf::Diagnostic*> all;
    for (const conf::Diagnostic& error : start.errors) {
        all.push_back(&error);
    }
    for (const conf::Diagnostic& warning : start.warnings) {
        all.push_back(&warning);
    }
    if (all.size() != check.output.diagnostics.size()) {
        return ::testing::AssertionFailure()
               << all.size() << " at the start, "
               << check.output.diagnostics.size() << " in the check";
    }
    for (std::size_t index = 0; index < all.size(); ++index) {
        if (conf::format(*all[index]) !=
                conf::format(check.output.diagnostics[index]) ||
            all[index]->severity != check.output.diagnostics[index].severity ||
            all[index]->notes.size() !=
                check.output.diagnostics[index].notes.size()) {
            return ::testing::AssertionFailure()
                   << conf::format(*all[index]) << " vs "
                   << conf::format(check.output.diagnostics[index]);
        }
    }
    return ::testing::AssertionSuccess();
}

TEST_F(CheckMode, StartAndCheckAgreeOnEveryFixture) {
    struct Case {
        std::string name;
        std::string text;
        conf::ProcessPredicate accepts;
        bool unwritable;
    };
    std::vector<Case> cases;
    for (const char* name :
         {"s3-valid-power-meter", "s5-valid-contract-examples",
          "s5-valid-fail-safe-defaults", "s5-valid-enums-from-file",
          "s5-valid-process-settings"}) {
        cases.push_back({name, pinned_file(name), &takes_modbus, false});
    }
    const std::string level =
        std::string(ONE_POINT) +
        "          - { name: level, access: rw, storage: volatile, address: "
        "{ table: holding, register: 2, type: uint16 } }\n";
    const std::string setpoint =
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: { value: 0 }, kind: setpoint, "
        "target: d1.level, no_feedback: true }\n";
    cases.push_back({"no zone (CF-641)",
                     expanded_text(one_device(ONE_POINT, NO_ZONE)),
                     &takes_drv_test, false});
    cases.push_back({"unwritable target (CF-641)",
                     expanded_text(one_device(level) + setpoint),
                     &takes_drv_test, true});
    cases.push_back(
        {"read-only target (CF-641)",
         expanded_text(one_device(ONE_POINT) +
                       "outputs:\n"
                       "  - { name: out1, area: a, safe_state: { value: 0 }, "
                       "kind: setpoint, target: d1.p, no_feedback: true }\n"),
         &takes_drv_test, false});
    cases.push_back(
        {"protocol refusal (CF-650)",
         expanded_text(one_device(
             "          - { name: p, address: { table: holding, register: 1, "
             "bit: 16 } }\n")),
         &takes_drv_test, false});
    cases.push_back({"valid", expanded_text(one_device(level) + setpoint),
                     &takes_drv_test, false});
    std::size_t refusals = 0;
    for (const Case& one : cases) {
        ASSERT_FALSE(one.text.empty()) << one.name;
        const TestProtocol protocol(one.unwritable);
        const FileCompile start =
            start_compile(one.text, one.accepts, protocol);
        const Fd in = input(one.text);
        const fs::path out_path = dir() / ("agree-" + std::to_string(refusals) +
                                           "-" + std::to_string(cases.size()));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd out(::open(out_path.c_str(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
        const std::vector<std::string_view> arguments{"--check"};
        const int status = run_check(
            arguments, protocol, one.accepts,
            {.input = in.get(), .output = out.get(), .error = out.get()});
        EXPECT_EQ(status == CHECK_ACCEPTED, start.status.ok()) << one.name;
        if (!start.status.ok()) {
            ++refusals;
            EXPECT_EQ(status, CHECK_REFUSED) << one.name;
        }
        const std::string lines = read_whole(out_path);
        const conf::CheckParse parsed =
            conf::parse_check_output(lines, status, files_of_any(one.text));
        ASSERT_TRUE(parsed.ok) << one.name << ": " << parsed.reason << "\n"
                               << lines;
        EXPECT_TRUE(same_diagnostics(start.report, parsed)) << one.name;
    }
    EXPECT_EQ(refusals, 4U);
}

#if !defined(SCADA_TEST_SANITIZER)

// Refuses every way to start a thread or a process with EPERM: a seccomp
// filter on the call's number, so that the test bites for root too, whom
// RLIMIT_NPROC does not limit. The numbers are those of <sys/syscall.h>; a
// call an architecture lacks (fork and vfork on arm64) is left out.
bool refuse_new_tasks() noexcept {
    constexpr std::uint32_t REFUSED = SECCOMP_RET_ERRNO | EPERM;
    // NOLINTBEGIN(hicpp-signed-bitwise,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays): the BPF macros of the kernel's interface
    std::vector<sock_filter> program{
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr))};
    const auto refuse = [&](long number) {
        program.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                                   static_cast<std::uint32_t>(number), 0, 1));
        program.push_back(BPF_STMT(BPF_RET | BPF_K, REFUSED));
    };
    refuse(SYS_clone);
#if defined(SYS_clone3)
    refuse(SYS_clone3);
#endif
#if defined(SYS_fork)
    refuse(SYS_fork);
#endif
#if defined(SYS_vfork)
    refuse(SYS_vfork);
#endif
    program.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    // NOLINTEND(hicpp-signed-bitwise,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    const sock_fprog filter{.len = static_cast<unsigned short>(program.size()),
                            .filter = program.data()};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl has no other form
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
}

// The exit status of `body`, run in a child under RLIMIT_NPROC 1 (13.1) and
// the filter above; -1 if the child did not exit.
template <class Body>
int in_limited_child(const Body& body) {
    const pid_t child = ::fork();
    if (child == 0) {
        const rlimit one{.rlim_cur = 1, .rlim_max = 1};
        if (::setrlimit(RLIMIT_NPROC, &one) != 0 || !refuse_new_tasks()) {
            ::_exit(CHILD_SETUP_FAILED);
        }
        ::_exit(body());
    }
    int status = 0;
    if (child < 0 || ::waitpid(child, &status, 0) != child ||
        !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

void* nothing(void* /*unused*/) { return nullptr; }

// The guard bites: in such a child no thread can be started.
TEST(CheckThreads, TheLimitedChildCannotStartAThread) {
    constexpr int STARTED = 3;
    constexpr int REFUSED = 4;
    EXPECT_EQ(in_limited_child([] {
                  pthread_t thread{};
                  if (::pthread_create(&thread, nullptr, &nothing, nullptr) ==
                      0) {
                      ::pthread_join(thread, nullptr);
                      return STARTED;
                  }
                  return REFUSED;
              }),
              REFUSED);
}

// The check runs there, a valid file and a refused one alike: it starts no
// thread (13.1: RLIMIT_NPROC 1 counts threads; the review of 8a-4).
TEST_F(CheckMode, TheCheckStartsNoThread) {
    const Fd valid = input(expanded_text(one_device(ONE_POINT)));
    const Fd refused = input(expanded_text(one_device(ONE_POINT, NO_ZONE)));
    const fs::path out_path = dir() / "nproc-out";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
    const auto check = [&](int in) {
        return [&out, in] {
            const std::vector<std::string_view> arguments{"--check"};
            return run_check(arguments, TestProtocol(), &takes_drv_test,
                             {.input = in, .output = out.get(), .error = 2});
        };
    };
    EXPECT_EQ(in_limited_child(check(valid.get())), CHECK_ACCEPTED);
    EXPECT_EQ(in_limited_child(check(refused.get())), CHECK_REFUSED);
}

#endif  // !SCADA_TEST_SANITIZER

TEST(CheckArguments, OnlyAFirstCheckAsksForTheCheckMode) {
    const std::vector<std::string_view> check{"--check"};
    const std::vector<std::string_view> later{"--base-dir", "--check"};
    const std::vector<std::string_view> none;
    EXPECT_TRUE(asks_for_check(check));
    EXPECT_FALSE(asks_for_check(later));
    EXPECT_FALSE(asks_for_check(none));
}

}  // namespace
}  // namespace scada::driver
