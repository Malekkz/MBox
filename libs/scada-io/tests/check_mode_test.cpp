// io's check mode (configuration schemas 13.1; D-358): `scada-io --check`
// compiles process io's expanded file, read from descriptor 3, with the I/O
// HAL's compile of the start, and answers as a protocol's check does. Run
// in this process, so that it runs in the sanitizer builds too (D-203).

#include "compile_fixture.h"
#include "io_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/check.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/io/io_hal.h"
#include "scada/io/process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigismember and NSIG are POSIX, declared here
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::io::test {
namespace {

namespace fs = std::filesystem;

constexpr const char* SIM = "backend: simulator";
// A configuration id is 64 hex digits (13.1).
constexpr std::string_view CONFIG_ID = std::string_view(
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");
constexpr mode_t OWNER_READ = 0400;
constexpr mode_t OWNER_READ_WRITE = 0600;

// An input `button` on line 3, and with `with_output` an output line `lamp`
// on line 5 that output `lamp_cmd` targets.
std::string lamp_tree(const std::string& channel, bool with_output) {
    std::string points =
        "          - { name: button, address: { line: 3, direction: input } "
        "}\n";
    if (!with_output) {
        return io_tree(channel, points);
    }
    points +=
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: hold } }\n";
    return io_tree(channel, points,
                   "  - { name: lamp_cmd, area: a, safe_state: off, kind: "
                   "single, target: d1.lamp, no_feedback: true }\n");
}

// The expanded file of `yaml` for process io, as stage 7 writes it: its
// `config_hash` null (13.1).
std::string expanded_text(const std::string& yaml) {
    std::optional<conf::ExpandedConfig> file = driver::test::expanded_of(yaml);
    if (!file) {
        ADD_FAILURE() << "the fixture does not expand";
        return {};
    }
    file->process = std::string(PROCESS);
    file->config_id = std::string(CONFIG_ID);
    file->config_hash.reset();
    for (conf::OutputAuthority& authority : file->authority) {
        // The fixture parses the tree as this file (compile_fixture.h).
        authority.at.file = "drivers/modbus/c1.yaml";
        authority.at.line = 1;
        authority.at.column = 1;
    }
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    file->process_settings.scan_period = "10ms";
    file->process_settings.io_priority = "80";
    EXPECT_TRUE(
        conf::resolve_process_settings(file->process_settings, file->process));
    const Result<std::string> text = conf::write_expanded_config(*file);
    EXPECT_TRUE(text.ok()) << text.status().message();
    return text.ok() ? text.value() : std::string();
}

// The whole of the file at `path`, read by its size.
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

// `scada-io --check` in this forked child, with `source` as descriptor 3
// and `out` as standard output, as stage 7 gives them; never returns.
[[noreturn]] void check_in_child(int source, int out) {
    constexpr int INPUT = 3;
    if (::dup2(source, INPUT) != INPUT ||
        ::dup2(out, STDOUT_FILENO) != STDOUT_FILENO) {
        ::_exit(EXIT_FAILURE);
    }
    const std::array<const char*, 2> argv{"scada-io", "--check"};
    ::_exit(run_process(argv));
}

// The exit status the signal-mask child gives when `run_process` changed
// its thread's mask: no exit status of the check.
constexpr int MASK_CHANGED = 99;

// The calling thread's signal mask, or nothing.
std::optional<sigset_t> thread_mask() {
    sigset_t mask{};
    if (::pthread_sigmask(SIG_SETMASK, nullptr, &mask) != 0) {
        return std::nullopt;
    }
    return mask;
}

// True if `first` and `second` hold the same signals.
bool same_signals(const sigset_t& first, const sigset_t& second) {
    for (int signal = 1; signal < NSIG; ++signal) {
        if (::sigismember(&first, signal) != ::sigismember(&second, signal)) {
            return false;
        }
    }
    return true;
}

// `scada-io --check` in this forked child, as `check_in_child`, ending
// MASK_CHANGED if it changed the thread's signal mask, else with its status.
[[noreturn]] void check_mask_in_child(int source, int out) {
    constexpr int INPUT = 3;
    const std::optional<sigset_t> before = thread_mask();
    if (!before || ::dup2(source, INPUT) != INPUT ||
        ::dup2(out, STDOUT_FILENO) != STDOUT_FILENO) {
        ::_exit(EXIT_FAILURE);
    }
    const std::array<const char*, 2> argv{"scada-io", "--check"};
    const int status = run_process(argv);
    const std::optional<sigset_t> after = thread_mask();
    ::_exit(after && same_signals(*before, *after) ? status : MASK_CHANGED);
}

// The wait status of `child`, once it has ended.
int wait_status(pid_t child) {
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
}

struct Ran {
    int status = -1;
    std::string out;
    std::string err;
};

class IoCheckMode : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-io-check-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        dir_ = temp->path();
        temp_.emplace(std::move(*temp));
    }

    // `text` in a new file of mode 0400, opened read-only.
    Fd input(std::string_view text) {
        const fs::path path = dir() / ("in" + std::to_string(++files_));
        std::ofstream(path, std::ios::binary) << text;
        ::chmod(path.c_str(), OWNER_READ);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    }

    // io's check on `yaml`'s expanded file, through the HAL's overload with
    // the HAL `scada-io --check` makes.
    Ran check(const std::string& yaml) {
        const Fd source = input(expanded_text(yaml));
        EXPECT_TRUE(source.valid());
        const fs::path out_path = dir() / ("out" + std::to_string(++files_));
        const fs::path err_path = dir() / ("err" + std::to_string(files_));
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                            OWNER_READ_WRITE));
        const Fd err(::open(err_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                            OWNER_READ_WRITE));
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)
        const driver::SystemClock clock;
        const IoHal hal(clock, IoHal::CHECK);
        const std::vector<std::string_view> arguments{"--check"};
        Ran ran;
        ran.status = driver::run_check(
            arguments, hal, &io_process,
            {.input = source.get(), .output = out.get(), .error = err.get()});
        ran.out = read_whole(out_path);
        ran.err = read_whole(err_path);
        return ran;
    }

    [[nodiscard]] const fs::path& dir() const { return dir_; }

private:
    std::optional<scada::test::TempDirectory> temp_;
    fs::path dir_;
    int files_ = 0;
};

TEST(IoProcess, TheCheckTakesOnlyIo) {
    EXPECT_TRUE(io_process("io"));
    EXPECT_FALSE(io_process("drv-modbus"));
    EXPECT_FALSE(io_process(""));
}

// A simulator tree that compiles is accepted.
TEST_F(IoCheckMode, AValidSimulatorTreeIsAccepted) {
    const Ran ran = check(lamp_tree(SIM, false));
    EXPECT_EQ(ran.status, driver::CHECK_ACCEPTED) << ran.err;
    // Its one line is the simulator's warning (CW-664, B.2): a warning
    // does not refuse.
    EXPECT_TRUE(ran.out.starts_with("CW-664\t")) << ran.out;
    EXPECT_EQ(std::ranges::count(ran.out, '\n'), 1) << ran.out;
}

// io's own codes reach stage 7 in the line form: CF-666 for a chip named by
// number (B.1, 0.26.1), placed at the channel.
TEST_F(IoCheckMode, AChipNamedByNumberIsCf666) {
    const Ran ran = check(lamp_tree("backend: gpio, chip: gpiochip0", false));
    EXPECT_EQ(ran.status, driver::CHECK_REFUSED) << ran.err;
    EXPECT_TRUE(ran.out.starts_with("CF-666\tdrivers/modbus/c1.yaml\t"))
        << ran.out;
    EXPECT_NE(ran.out.find("name the chip by its label"), std::string::npos)
        << ran.out;
}

// CF-669 (B.1, D-387) reaches stage 7 the same way, for a chip label too
// long for the kernel's field, placed at the channel.
TEST_F(IoCheckMode, AChipLabelTooLongIsCf669) {
    const std::string chip(GPIO_NAME_BYTES, 'g');
    const Ran ran = check(lamp_tree("backend: gpio, chip: " + chip, false));
    EXPECT_EQ(ran.status, driver::CHECK_REFUSED) << ran.err;
    EXPECT_TRUE(ran.out.starts_with("CF-669\tdrivers/modbus/c1.yaml\t"))
        << ran.out;
    EXPECT_NE(ran.out.find("is longer than 31 bytes"), std::string::npos)
        << ran.out;
}

// CF-670 (B.2, D-405) reaches stage 7 the same way: a `filter` or `clamp`
// that no backend applies yet, placed at the key.
TEST_F(IoCheckMode, AFilterOrClampIsCf670) {
    for (const char* keys : {"filter: 500ms", "clamp: [0, 5]"}) {
        SCOPED_TRACE(keys);
        const Ran ran = check(io_tree(
            SIM, std::string("          - { name: level, address: { channel: "
                             "in_voltage0, ") +
                     keys + " } }\n"));
        EXPECT_EQ(ran.status, driver::CHECK_REFUSED) << ran.err;
        EXPECT_TRUE(ran.out.starts_with("CF-670\tdrivers/modbus/c1.yaml\t"))
            << ran.out;
        EXPECT_NE(ran.out.find("is not applied in this version"),
                  std::string::npos)
            << ran.out;
    }
}

// CF-672 (#664) reaches stage 7 the same way: `invert` on a scada-io line,
// placed at the key.
TEST_F(IoCheckMode, AnInvertedLineIsCf672) {
    const Ran ran = check(
        io_tree(SIM,
                "          - { name: button, invert: true, address: { line: 3, "
                "direction: input } }\n"));
    EXPECT_EQ(ran.status, driver::CHECK_REFUSED) << ran.err;
    EXPECT_TRUE(ran.out.starts_with("CF-672\tdrivers/modbus/c1.yaml\t"))
        << ran.out;
    EXPECT_NE(ran.out.find("button: invert is not used on scada-io lines; "
                           "use active_low"),
              std::string::npos)
        << ran.out;
}

// CF-663 (B.2): an output line that no output targets.
TEST_F(IoCheckMode, AnOutputLineNoOutputTargetsIsCf663) {
    const Ran ran = check(io_tree(
        SIM,
        "          - { name: spare, access: rw, storage: volatile, address: { "
        "line: 7, direction: output, at_start: hold } }\n"));
    EXPECT_EQ(ran.status, driver::CHECK_REFUSED) << ran.err;
    EXPECT_TRUE(ran.out.starts_with("CF-663\t")) << ran.out;
}

// CF-665 (B.3, B.5) at stage 7: a `profile` on an output, and one without
// `type`. Validation leaves both to this check (D-361), as it does every
// code of B.5.
TEST_F(IoCheckMode, AProfileOnAnOutputOrWithoutTypeIsCf665) {
    const Ran output = check(io_tree(
        SIM,
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: hold, profile: { type: "
        "constant } } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    EXPECT_EQ(output.status, driver::CHECK_REFUSED) << output.err;
    EXPECT_TRUE(output.out.starts_with("CF-665\t")) << output.out;
    EXPECT_NE(output.out.find("an output takes none"), std::string::npos)
        << output.out;
    const Ran untyped = check(io_tree(
        SIM,
        "          - { name: level, address: { channel: in0, profile: { "
        "period: 1s } } }\n"));
    EXPECT_EQ(untyped.status, driver::CHECK_REFUSED) << untyped.err;
    EXPECT_TRUE(untyped.out.starts_with("CF-665\t")) << untyped.out;
    EXPECT_NE(untyped.out.find("type is missing"), std::string::npos)
        << untyped.out;
}

// A gpio and an iio channel compile without any device being opened: the
// check runs where no GPIO or IIO exists (this container has neither).
TEST_F(IoCheckMode, GpioAndIioChannelsAreCheckedWithoutTheirDevices) {
    EXPECT_EQ(check(lamp_tree("backend: gpio, chip: board", false)).status,
              driver::CHECK_ACCEPTED);
    const Ran iio = check(io_tree(
        "backend: iio, device: adc0",
        "          - { name: level, value_type: float64, address: { channel: "
        "in_voltage0, direction: input } }\n"));
    EXPECT_EQ(iio.status, driver::CHECK_ACCEPTED) << iio.err << iio.out;
}

// A tree with a simulator output is accepted by the check, as R-22
// requires, and scada-io's start serves it (`IoOutputs` in
// scada-driver-scan-integration-test). An output on a `gpio` channel, whose
// outputs no build serves yet, is CF-671 at its target line (D-305), so it
// is not committed; scada-io's start runs such a channel of an older tree
// as not run (`io-outputs-not-served`).
TEST_F(IoCheckMode, ASimulatorOutputIsAcceptedAndAGpioOneIsCf671) {
    const Ran simulator = check(lamp_tree(SIM, true));
    EXPECT_EQ(simulator.status, driver::CHECK_ACCEPTED)
        << simulator.err << simulator.out;
    const Ran gpio = check(lamp_tree("backend: gpio, chip: board", true));
    EXPECT_EQ(gpio.status, driver::CHECK_REFUSED) << gpio.err << gpio.out;
    EXPECT_TRUE(gpio.out.starts_with("CF-671\t")) << gpio.out;
    EXPECT_NE(gpio.out.find("output lamp_cmd: a gpio channel serves no "
                            "outputs yet"),
              std::string::npos)
        << gpio.out;
}

// run_process takes `--check` before anything else and passes it to the
// check whole: another argument after it is refused by the check (exit 2,
// its usage line), not by the option parser (D-358; the lead's condition).
TEST(IoProcessCheck, CheckWithAnotherArgumentIsExitTwoFromTheCheck) {
    const std::array<const char*, 3> argv{"scada-io", "--check", "extra"};
    ::testing::internal::CaptureStderr();
    const int status = run_process(argv);
    const std::string err = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(status, driver::CHECK_NOT_RUN);
    EXPECT_NE(err.find("check: usage: --check"), std::string::npos) << err;
}

// `--check` after another argument is not the check mode: the option
// parser refuses it, with its reason and the usage.
TEST(IoProcessCheck, CheckAfterAnotherArgumentIsAMalformedCommandLine) {
    const std::array<const char*, 4> argv{"scada-io", "--store", "s",
                                          "--check"};
    ::testing::internal::CaptureStderr();
    const int status = run_process(argv);
    const std::string err = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(status, driver::EXIT_USAGE);
    EXPECT_NE(err.find("--check must be the only argument"), std::string::npos)
        << err;
}

// The whole process, as stage 7 runs it: `scada-io --check` with the file on
// descriptor 3 and the diagnostics on standard output. In a child, whose
// descriptors 1 and 3 the test sets.
TEST_F(IoCheckMode, ScadaIoCheckReadsDescriptorThree) {
    const Fd source = input(
        expanded_text(lamp_tree("backend: gpio, chip: gpiochip0", false)));
    ASSERT_TRUE(source.valid());
    const fs::path out_path = dir() / "process-out";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
    ASSERT_TRUE(out.valid());
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        check_in_child(source.get(), out.get());
    }
    const int status = wait_status(child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), driver::CHECK_REFUSED);
    EXPECT_TRUE(read_whole(out_path).starts_with("CF-666\t"))
        << read_whole(out_path);
}

// `scada-io --check` itself, through run_process, refuses a gpio output
// (CF-671): its HAL is the check mode's, not the run-time one, which would
// accept the tree and mark the channel not run (D-305).
TEST_F(IoCheckMode, ScadaIoCheckRefusesAGpioOutputAsCf671) {
    const Fd source =
        input(expanded_text(lamp_tree("backend: gpio, chip: board", true)));
    ASSERT_TRUE(source.valid());
    const fs::path out_path = dir() / "gpio-output-out";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
    ASSERT_TRUE(out.valid());
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        check_in_child(source.get(), out.get());
    }
    const int status = wait_status(child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), driver::CHECK_REFUSED);
    EXPECT_TRUE(read_whole(out_path).starts_with("CF-671\t"))
        << read_whole(out_path);
}

// The check runs before the stop signals are blocked (the C++ review of
// PR 561): `scada-io --check` leaves the calling thread's signal mask as it
// found it, where `block_stop_signals` first would block SIGTERM and the
// rest.
TEST_F(IoCheckMode, TheCheckLeavesTheSignalMaskUnchanged) {
    const Fd source =
        input(expanded_text(lamp_tree("backend: gpio, chip: board", false)));
    ASSERT_TRUE(source.valid());
    const fs::path out_path = dir() / "mask-out";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
    ASSERT_TRUE(out.valid());
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        check_mask_in_child(source.get(), out.get());
    }
    const int status = wait_status(child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_NE(WEXITSTATUS(status), MASK_CHANGED)
        << "run_process changed the signal mask";
    EXPECT_EQ(WEXITSTATUS(status), driver::CHECK_ACCEPTED)
        << read_whole(out_path);
}

}  // namespace
}  // namespace scada::io::test
