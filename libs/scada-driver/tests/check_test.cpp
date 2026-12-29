// The check mode of a driver executable (configuration schemas 13.1; slice
// 8a-4, D-211), run in this process through `run_check`: the sanitizer
// builds test it this way, never as a check child (D-203).

#include "scada/driver/check.h"

#include "compile_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/test/temp_directory.h"
#include "test_hal.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): sigtimedwait is POSIX, declared here
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

namespace fs = std::filesystem;
using test::one_device;
using test::TestProtocol;

constexpr std::string_view CONFIG_ID = std::string_view(
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");

// The modes of the files the tests make: the input read-only, as stage 7
// writes it (13.1), and the rest the owner's to write.
constexpr mode_t OWNER_READ = 0400;
constexpr mode_t OWNER_READ_WRITE = 0600;

constexpr std::string_view ONE_POINT =
    "          - { name: p, address: { table: holding, register: 1, type: "
    "uint16 } }\n";

// One input of the test HAL (test_hal.h), for the HAL's overload (D-358).
constexpr std::string_view HAL_POINT =
    "          - { name: p, address: { line: 1, direction: input } }\n";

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
    file->config_id = std::string(CONFIG_ID);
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
        ::chmod(path.c_str(),
                flags == O_RDONLY ? OWNER_READ : OWNER_READ_WRITE);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return Fd(::open(path.c_str(), flags | O_CLOEXEC));
    }

    // The check on `source` with `arguments`; its outputs through files.
    Ran run(int source, const std::vector<std::string_view>& arguments,
            const FrameProtocol& protocol) {
        return run_with(source, [&](const CheckDescriptors& descriptors) {
            return run_check(arguments, protocol, &takes_drv_test, descriptors);
        });
    }
    // As above through the HAL's overload (D-358).
    Ran run_hal(int source, const std::vector<std::string_view>& arguments,
                const Hal& hal) {
        return run_with(source, [&](const CheckDescriptors& descriptors) {
            return run_check(arguments, hal, &takes_drv_test, descriptors);
        });
    }
    Ran run_hal_text(std::string_view text, const Hal& hal) {
        const Fd source = input(text);
        EXPECT_TRUE(source.valid());
        return run_hal(source.get(), {"--check"}, hal);
    }

    // `check` on `source`, given the descriptors; its outputs through files.
    template <class Check>
    Ran run_with(int source, const Check& check) {
        const fs::path out_path = dir_ / ("out" + std::to_string(++files_));
        const fs::path err_path = dir_ / ("err" + std::to_string(files_));
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                            OWNER_READ_WRITE));
        const Fd err(::open(err_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                            OWNER_READ_WRITE));
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)
        Ran ran;
        ran.status =
            check({.input = source, .output = out.get(), .error = err.get()});
        ran.out = slurp(out_path);
        ran.err = slurp(err_path);
        return ran;
    }
    Ran run(int source, const FrameProtocol& protocol = TestProtocol()) {
        return run(source, {"--check"}, protocol);
    }
    Ran run_text(std::string_view text,
                 const FrameProtocol& protocol = TestProtocol()) {
        const Fd source = input(text);
        EXPECT_TRUE(source.valid());
        return run(source.get(), protocol);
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
bool takes_any(std::string_view /*process*/) noexcept {
    return true;
}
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

// Two devices on channel c1, units 1 and 2, each a setpoint output on a
// register written in a list of two steps (the test protocol's `write:
// { steps: 2 }`), `write_timeout` 30 s: each list 60,040 ms, capped at
// the order's lifetime of 60 s, a stop budget of 122,000 ms (D-286).
std::string past_stop_budget() {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp }\n"
        "    devices:\n";
    for (const char* unit : {"1", "2"}) {
        text += std::string("      - name: d") + unit +
                "\n        unit_id: " + unit +
                "\n        write_timeout: 30s\n        points:\n"
                "          - { name: sp, access: rw, storage: volatile, "
                "address: { table: holding, register: 2, type: int16, write: "
                "{ steps: 2 } } }\n";
    }
    text +=
        "outputs:\n"
        "  - { name: o1, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.sp, no_feedback: true }\n"
        "  - { name: o2, area: a, safe_state: hold, kind: setpoint, target: "
        "d2.sp, no_feedback: true }\n";
    return text;
}

// The owner's ruling of 2026-12-13 (#105; D-286): validation, through the
// check mode, refuses a channel whose stop budget exceeds 62 s: CF-645 at
// the channel, exit 1.
TEST_F(CheckMode, AChannelPastTheStopBudgetIsCf645) {
    const Ran ran = run_text(expanded_text(past_stop_budget()));
    ASSERT_EQ(ran.status, CHECK_REFUSED) << ran.err;
    EXPECT_NE(ran.out.find("CF-645\t"), std::string::npos) << ran.out;
    EXPECT_NE(ran.out.find("channel c1: stop budget 122000 ms exceeds "
                           "62000 ms (lists of several writes: d1 60000 ms, "
                           "d2 60000 ms)"),
              std::string::npos)
        << ran.out;
}

// #521's gateway: `units` devices of one point each in poll group `fast`
// (1 s), behind a channel paced at 100 ms (CS 10.6, D-341).
std::string paced_gateway(int units) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, min_request_interval: 100ms, "
        "poll_groups: { fast: { period: 1s, priority: 1 } } }\n"
        "    devices:\n";
    for (int unit = 1; unit <= units; ++unit) {
        const std::string number = std::to_string(unit);
        text += "      - name: d";
        text += number;
        text += "\n        unit_id: ";
        text += number;
        text +=
            "\n        points:\n"
            "          - { name: p, poll_group: fast, address: { table: "
            "holding, register: 1, type: uint16 } }\n";
    }
    return text;
}

// The same gateway with no `poll_groups`: the default groups (CS 4.6).
std::string unlisted_gateway(int units) {
    std::string text = paced_gateway(units);
    const std::string listed =
        ", poll_groups: { fast: { period: 1s, priority: 1 } }";
    text.erase(text.find(listed), listed.size());
    return text;
}

// A place in a text, counted from 1 as a diagnostic counts it.
struct Place {
    std::uint32_t line = 0;
    std::uint32_t column = 0;
};

// The place of the first `word` that follows the first `after` in `text`.
Place place_of(std::string_view text, std::string_view after,
               std::string_view word) {
    const std::size_t found = text.find(word, text.find(after));
    const std::size_t line_start = text.rfind('\n', found);
    const auto lines = std::count(
        text.begin(), text.begin() + static_cast<std::ptrdiff_t>(found), '\n');
    return Place{
        .line = static_cast<std::uint32_t>(lines + 1),
        .column = static_cast<std::uint32_t>(
            line_start == std::string_view::npos ? found + 1
                                                 : found - line_start)};
}

// CW-606 is a warning of the check (CS 0.29, 13.1): exit 0, its line read
// back by scada-conf's parser at the group's place. 10 units fill the
// period exactly and give nothing; 20 need about 2 s.
TEST_F(CheckMode, AGroupItsPacingCannotServeIsCw606AndExitZero) {
    const Ran fits = run_text(expanded_text(paced_gateway(10)));
    EXPECT_EQ(fits.status, CHECK_ACCEPTED) << fits.err;
    EXPECT_EQ(fits.out, "");

    const std::string text = expanded_text(paced_gateway(20));
    const Ran ran = run_text(text);
    ASSERT_EQ(ran.status, CHECK_ACCEPTED) << ran.err;
    const conf::CheckParse parsed =
        conf::parse_check_output(ran.out, ran.status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << ran.out;
    ASSERT_EQ(parsed.output.diagnostics.size(), 1U) << ran.out;
    const conf::Diagnostic& warning = parsed.output.diagnostics.front();
    EXPECT_EQ(conf::code_text(warning), "CW-606");
    EXPECT_EQ(warning.severity, conf::Severity::WARNING);
    EXPECT_EQ(warning.message,
              "channel c1: poll group fast needs about 2s per cycle at the "
              "configured pacing, its period is 1s");
    EXPECT_EQ(warning.location.file, "drivers/modbus/c1.yaml");
    // At the group's entry in the channel's `poll_groups` (D-341, #546).
    const Place group = place_of(paced_gateway(20), "poll_groups: { ", "fast");
    EXPECT_EQ(warning.location.line, group.line) << ran.out;
    EXPECT_EQ(warning.location.column, group.column) << ran.out;
}

// A channel with the default groups gets CW-606 at the channel itself
// (D-341, #546): 20 units at 100 ms need about 2 s, more than the default
// group `fast` (200 ms).
TEST_F(CheckMode, TheDefaultGroupsAreWarnedAtTheChannel) {
    const std::string yaml = unlisted_gateway(20);
    const std::string text = expanded_text(yaml);
    const Ran ran = run_text(text);
    ASSERT_EQ(ran.status, CHECK_ACCEPTED) << ran.err;
    const conf::CheckParse parsed =
        conf::parse_check_output(ran.out, ran.status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << ran.out;
    ASSERT_EQ(parsed.output.diagnostics.size(), 1U) << ran.out;
    const conf::Diagnostic& warning = parsed.output.diagnostics.front();
    EXPECT_EQ(conf::code_text(warning), "CW-606");
    EXPECT_EQ(warning.message,
              "channel c1: poll group fast needs about 2s per cycle at the "
              "configured pacing, its period is 200ms");
    const Place channel = place_of(yaml, "  - ", "protocol");
    EXPECT_EQ(warning.location.line, channel.line) << ran.out;
    EXPECT_EQ(warning.location.column, channel.column) << ran.out;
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

// CF-646 (DI 17.1; #136 c69, D-363) reaches stage 7 in the line form: an
// output whose target has `invert: true` and an explicit write encoding.
TEST_F(CheckMode, InvertWithAWriteEncodingIsCf646) {
    const std::string text = expanded_text(
        one_device(std::string(ONE_POINT) +
                   "          - { name: lamp, access: wo, storage: volatile, "
                   "invert: true, address: { table: coil, register: 20, "
                   "write: { values: { true: 0, false: 1 } } } }\n") +
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: hold, kind: single, target: "
        "d1.lamp, no_feedback: true }\n");
    const Ran ran = run_text(text);
    ASSERT_EQ(ran.status, CHECK_REFUSED) << ran.err;
    EXPECT_TRUE(ran.out.starts_with("CF-646\t")) << ran.out;
}

// What the check cannot run on is exit 2, with the reason on the error
// descriptor and nothing on standard output.
TEST_F(CheckMode, WhatItCannotRunOnIsExitTwo) {
    const std::string good = expanded_text(one_device(ONE_POINT));
    {
        // A path: the file comes as descriptor 3 (Q6).
        const Fd source = input(good);
        const Ran ran =
            run(source.get(), {"--check", "file.json"}, TestProtocol());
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
    ASSERT_EQ(::mkfifo(fifo.c_str(), OWNER_READ_WRITE), 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd reader(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    ASSERT_TRUE(reader.valid());
    EXPECT_EQ(run(reader.get()).status, CHECK_NOT_RUN);
}

// An output that cannot be written is exit 2: a check must not exit 1 with
// errors nobody read.
TEST_F(CheckMode, AnOutputThatCannotBeWrittenIsExitTwo) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const Fd source = input(text);
    std::array<int, 2> ends{};
    ASSERT_EQ(::pipe(ends.data()), 0);
    ::close(ends[0]);  // no reader: a write fails with EPIPE
    const Fd writer(ends[1]);
    const fs::path err_path = dir() / "err-pipe";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd err(::open(err_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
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
                        {.input = source.get(),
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
FileCompile start_compile(std::string_view text, conf::ProcessPredicate accepts,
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
    all.reserve(start.errors.size() + start.warnings.size());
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

// The check and the start give the same diagnostics: one compile_file
// (the review of 8a-4).
TEST_F(CheckMode, TheCheckGivesWhatTheStartsCompileGives) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const Ran ran = run_text(text);
    const conf::CheckParse parsed =
        conf::parse_check_output(ran.out, ran.status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason;
    const FileCompile start =
        start_compile(text, &takes_drv_test, TestProtocol());
    EXPECT_FALSE(start.report.errors.empty());
    EXPECT_TRUE(same_diagnostics(start.report, parsed));
}

struct AgreementCase {
    std::string name;
    std::string text;
    conf::ProcessPredicate accepts;
    bool unwritable;
};

// The pinned files, then the refusing fixtures and a valid one.
std::vector<AgreementCase> agreement_cases() {
    std::vector<AgreementCase> cases;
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
    cases.push_back({"stop budget (CF-645)", expanded_text(past_stop_budget()),
                     &takes_drv_test, false});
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
    return cases;
}

// How the check on one case compared with the start's compile.
struct Agreement {
    bool refused = false;
    // Empty when they agree.
    std::string failure;
};

// The check on `one`, read from `source`, its lines written to `out_path`,
// against the start's compile of the same file.
Agreement check_agrees(const AgreementCase& one, int source,
                       const fs::path& out_path) {
    const TestProtocol protocol(one.unwritable);
    const FileCompile start = start_compile(one.text, one.accepts, protocol);
    Agreement agreement{.refused = !start.status.ok(), .failure = {}};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(),
                        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                        OWNER_READ_WRITE));
    const std::vector<std::string_view> arguments{"--check"};
    const int status =
        run_check(arguments, protocol, one.accepts,
                  {.input = source, .output = out.get(), .error = out.get()});
    const int expected = agreement.refused ? CHECK_REFUSED : CHECK_ACCEPTED;
    const std::string lines = read_whole(out_path);
    if (status != expected) {
        agreement.failure = "exit " + std::to_string(status) + ", not " +
                            std::to_string(expected) + "\n" + lines;
        return agreement;
    }
    const conf::CheckParse parsed =
        conf::parse_check_output(lines, status, files_of_any(one.text));
    if (!parsed.ok) {
        agreement.failure = parsed.reason + "\n" + lines;
        return agreement;
    }
    const ::testing::AssertionResult same =
        same_diagnostics(start.report, parsed);
    if (!same) {
        agreement.failure = same.message();
    }
    return agreement;
}

TEST_F(CheckMode, StartAndCheckAgreeOnEveryFixture) {
    const std::vector<AgreementCase> cases = agreement_cases();
    std::size_t refusals = 0;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const AgreementCase& one = cases[index];
        ASSERT_FALSE(one.text.empty()) << one.name;
        const Fd source = input(one.text);
        const Agreement agreement = check_agrees(
            one, source.get(), dir() / ("agree-" + std::to_string(index)));
        EXPECT_EQ(agreement.failure, "") << one.name;
        refusals += agreement.refused ? 1 : 0;
    }
    EXPECT_EQ(refusals, 5U);  // CF-645 among them (D-286)
}

// The test protocol, with a `configure` that does one thing wrong after
// its own: gives a diagnostic of `code`, or with no code refuses with no
// diagnostic at all.
class FaultyProtocol final : public FrameProtocol {
public:
    explicit FaultyProtocol(std::optional<std::uint16_t> code) : code_(code) {}

    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        const Status status = inner_.configure(config, out, errors);
        if (!status.ok()) {
            return status;
        }
        if (!code_.has_value()) {
            return {StatusCode::INVALID_ARGUMENT, "refused, and nothing said"};
        }
        try {
            errors.error(
                *code_,
                {.file = "drivers/modbus/c1.yaml", .line = 1, .column = 1},
                "a code the protocol should not give");
        } catch (const std::bad_alloc&) {
            return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
        }
        return {};
    }
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept override {
        return inner_.device_caps(device);
    }
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override {
        return inner_.point_caps(point);
    }
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& rules,
                              ReadPlan& out) const noexcept override {
        return inner_.plan(device, rules, out);
    }
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept override {
        return inner_.encode(device, channel, request, attempt, out);
    }
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override {
        return inner_.frame_state(request, attempt, received);
    }
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& out) const noexcept override {
        return inner_.decode(device, state, request, attempt, frame, out);
    }

private:
    TestProtocol inner_;
    std::optional<std::uint16_t> code_;
};

// A check whose protocol gave a diagnostic of `code` ran as `ran`: exit 2
// with nothing written and the code named.
::testing::AssertionResult not_run_for(const Ran& ran, std::uint16_t code) {
    if (ran.status != CHECK_NOT_RUN || !ran.out.empty() ||
        ran.err.find("code " + std::to_string(code)) == std::string::npos) {
        return ::testing::AssertionFailure()
               << code << ": exit " << ran.status << ", out " << ran.out
               << ", err " << ran.err;
    }
    return ::testing::AssertionSuccess();
}

// A code outside the check's range is a fault of the driver, exit 2 with
// nothing on standard output: the reader would refuse the whole output
// (13.1; the review of PR 260). CF-640 and CF-700 are each one past an
// end of 641 to 699; CF-113 is validation's limit code; 0 is no code.
TEST_F(CheckMode, ACodeOutsideTheRangeIsExitTwo) {
    const std::string text = expanded_text(one_device(ONE_POINT));
    EXPECT_TRUE(not_run_for(run_text(text, FaultyProtocol(0)), 0));
    EXPECT_TRUE(not_run_for(run_text(text, FaultyProtocol(113)), 113));
    EXPECT_TRUE(not_run_for(run_text(text, FaultyProtocol(640)), 640));
    EXPECT_TRUE(not_run_for(run_text(text, FaultyProtocol(700)), 700));
}

// Each end of the range is the check's own: exit 1, the line written.
TEST_F(CheckMode, EachEndOfTheRangeIsWritten) {
    const std::string text = expanded_text(one_device(ONE_POINT));
    const Ran first = run_text(text, FaultyProtocol(641));
    EXPECT_EQ(first.status, CHECK_REFUSED) << first.err;
    EXPECT_TRUE(first.out.starts_with("CF-641\t")) << first.out;
    const Ran last = run_text(text, FaultyProtocol(699));
    EXPECT_EQ(last.status, CHECK_REFUSED) << last.err;
    EXPECT_TRUE(last.out.starts_with("CF-699\t")) << last.out;
}

// A compile that fails with no error to report is exit 2, never exit 1
// with no CF line (13.1).
TEST_F(CheckMode, ARefusalWithNoErrorLineIsExitTwo) {
    const Ran ran = run_text(expanded_text(one_device(ONE_POINT)),
                             FaultyProtocol(std::nullopt));
    EXPECT_EQ(ran.status, CHECK_NOT_RUN);
    EXPECT_EQ(ran.out, "");
    EXPECT_NE(ran.err.find("without an error to report"), std::string::npos)
        << ran.err;
}

// The test HAL with a `describe_channels` that gives a diagnostic of
// `code` after its own: the HAL's overload of the check judges codes as the
// protocol's does (D-358).
class FaultyHal final : public Hal {
public:
    explicit FaultyHal(std::uint16_t code,
                       conf::Severity severity = conf::Severity::ERROR)
        : code_(code), severity_(severity) {}

    [[nodiscard]] Status describe_channels(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        const Status status = inner_.describe_channels(config, out, errors);
        if (!status.ok()) {
            return status;
        }
        try {
            const conf::Location place{
                .file = "drivers/test/c1.yaml", .line = 1, .column = 1};
            if (severity_ == conf::Severity::WARNING) {
                errors.warning(code_, place,
                               "a code the HAL may or may not give");
            } else {
                errors.error(code_, place,
                             "a code the HAL may or may not give");
            }
        } catch (const std::bad_alloc&) {
            return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
        }
        return {};
    }
    [[nodiscard]] HalStatus open_channel(
        const CompiledChannel& channel, OpenKind kind,
        std::unique_ptr<HalChannelState>& state) const noexcept override {
        return inner_.open_channel(channel, kind, state);
    }
    void close_channel(const CompiledChannel& channel,
                       HalChannelState& state) const noexcept override {
        inner_.close_channel(channel, state);
    }
    [[nodiscard]] HalPlacement placement(
        const CompiledChannel& channel,
        const HalChannelState& state) const noexcept override {
        return inner_.placement(channel, state);
    }
    void found_levels(const CompiledChannel& channel,
                      const HalChannelState& state,
                      std::span<LineLevel> out) const noexcept override {
        inner_.found_levels(channel, state, out);
    }
    void classify_change(const CompiledChannel& old,
                         const CompiledChannel& next,
                         std::span<LineChange> out) const noexcept override {
        inner_.classify_change(old, next, out);
    }
    [[nodiscard]] HalStatus release_lines(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept override {
        return inner_.release_lines(old, next, changes, state);
    }
    [[nodiscard]] HalStatus reconfigure_channel(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept override {
        return inner_.reconfigure_channel(old, next, changes, state);
    }
    [[nodiscard]] bool reconfigures(
        const CompiledChannel& old,
        const CompiledChannel& next) const noexcept override {
        return inner_.reconfigures(old, next);
    }
    SCADA_RT [[nodiscard]] HalStatus read_inputs(
        const CompiledChannel& channel, HalChannelState& state,
        SampleSink& out) const noexcept override {
        return inner_.read_inputs(channel, state, out);
    }
    SCADA_RT [[nodiscard]] HalStatus write_outputs(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept override {
        return inner_.write_outputs(channel, state, writes, results);
    }
    SCADA_RT [[nodiscard]] HalStatus set_safe_state(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept override {
        return inner_.set_safe_state(channel, state, writes, results);
    }

private:
    mutable test::TestLines lines_;
    test::TestHal inner_{lines_};
    std::uint16_t code_;
    conf::Severity severity_;
};

// A HAL's tree that compiles is accepted with no line, and nothing of the
// HAL but its compile is called: no line is requested (D-358; DI 13.5).
TEST_F(CheckMode, AHalsValidFileIsAcceptedWithNoLine) {
    test::TestLines lines;
    const test::TestHal hal(lines);
    const Ran ran = run_hal_text(expanded_text(one_device(HAL_POINT)), hal);
    EXPECT_EQ(ran.status, CHECK_ACCEPTED) << ran.err;
    EXPECT_EQ(ran.out, "");
    for (const test::TestLines::Line& line : lines.lines) {
        EXPECT_FALSE(line.requested);
    }
}

// The range of codes is the same for both overloads (the lead, D-358):
// outside it, exit 2 with nothing written; each end, exit 1 with its line.
TEST_F(CheckMode, TheHalsCodesAreJudgedAsAProtocolsAre) {
    const std::string text = expanded_text(one_device(HAL_POINT));
    EXPECT_TRUE(not_run_for(run_hal_text(text, FaultyHal(0)), 0));
    EXPECT_TRUE(not_run_for(run_hal_text(text, FaultyHal(113)), 113));
    EXPECT_TRUE(not_run_for(run_hal_text(text, FaultyHal(640)), 640));
    EXPECT_TRUE(not_run_for(run_hal_text(text, FaultyHal(700)), 700));
    const Ran first = run_hal_text(text, FaultyHal(641));
    EXPECT_EQ(first.status, CHECK_REFUSED) << first.err;
    EXPECT_TRUE(first.out.starts_with("CF-641\t")) << first.out;
    const Ran last = run_hal_text(text, FaultyHal(699));
    EXPECT_EQ(last.status, CHECK_REFUSED) << last.err;
    EXPECT_TRUE(last.out.starts_with("CF-699\t")) << last.out;
}

// The two warnings outside the range, CW-606 and CW-608, are allowed
// through the HAL's overload as through the protocol's, and only as
// warnings: the same codes as errors are a fault (exit 2).
TEST_F(CheckMode, TheHalsCw606AndCw608AreAllowedAsWarningsOnly) {
    const std::string text = expanded_text(one_device(HAL_POINT));
    for (const std::uint16_t code : {std::uint16_t{606}, std::uint16_t{608}}) {
        const std::string name = "CW-" + std::to_string(code) + "\t";
        const Ran warned =
            run_hal_text(text, FaultyHal(code, conf::Severity::WARNING));
        EXPECT_EQ(warned.status, CHECK_ACCEPTED) << code << warned.err;
        EXPECT_TRUE(warned.out.starts_with(name)) << warned.out;
        EXPECT_TRUE(not_run_for(run_hal_text(text, FaultyHal(code)), code));
    }
}

// The HAL's overload takes `--check` alone, as the protocol's does.
TEST_F(CheckMode, TheHalsCheckTakesCheckAlone) {
    test::TestLines lines;
    const test::TestHal hal(lines);
    const std::string text = expanded_text(one_device(HAL_POINT));
    const Fd source = input(text);
    ASSERT_TRUE(source.valid());
    const Ran extra = run_hal(source.get(), {"--check", "extra"}, hal);
    EXPECT_EQ(extra.status, CHECK_NOT_RUN);
    EXPECT_EQ(extra.out, "");
    const Ran none = run_hal(source.get(), {}, hal);
    EXPECT_EQ(none.status, CHECK_NOT_RUN);
}

#if !defined(SCADA_TEST_SANITIZER)

// A child that could not set its limits.
constexpr int CHILD_SETUP_FAILED = 99;

// Refuses every way to start a thread or a process with EPERM: a seccomp
// filter on the call's number, so that the test bites for root too, whom
// RLIMIT_NPROC does not limit. The numbers are those of <sys/syscall.h>; a
// call an architecture lacks (fork and vfork on arm64) is left out.
// One instruction of a classic BPF program (linux/filter.h), built without
// the kernel's macros, whose C casts the coding standard bans.
sock_filter bpf(unsigned code, std::uint32_t operand, std::uint8_t if_true = 0,
                std::uint8_t if_false = 0) {
    return sock_filter{.code = static_cast<std::uint16_t>(code),
                       .jt = if_true,
                       .jf = if_false,
                       .k = operand};
}

bool refuse_new_tasks() noexcept {
    constexpr std::uint32_t REFUSED = SECCOMP_RET_ERRNO | EPERM;
    // NOLINTBEGIN(hicpp-signed-bitwise): the BPF opcode bits of the kernel's interface
    std::vector<sock_filter> program{
        bpf(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr))};
    const auto refuse = [&](long number) {
        program.push_back(bpf(BPF_JMP | BPF_JEQ | BPF_K,
                              static_cast<std::uint32_t>(number), 0, 1));
        program.push_back(bpf(BPF_RET | BPF_K, REFUSED));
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
    program.push_back(bpf(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    // NOLINTEND(hicpp-signed-bitwise)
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

void* nothing(void* /*unused*/) {
    return nullptr;
}

// The guard bites: in such a child no thread can be started.
TEST(CheckThreads, TheLimitedChildCannotStartAThread) {
    constexpr int STARTED = 3;
    constexpr int REFUSED = 4;
    EXPECT_EQ(
        in_limited_child([] {
            pthread_t thread{};
            if (::pthread_create(&thread, nullptr, &nothing, nullptr) == 0) {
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
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
    const auto check = [&](int source) {
        return [&out, source] {
            const std::vector<std::string_view> arguments{"--check"};
            return run_check(
                arguments, TestProtocol(), &takes_drv_test,
                {.input = source, .output = out.get(), .error = 2});
        };
    };
    EXPECT_EQ(in_limited_child(check(valid.get())), CHECK_ACCEPTED);
    EXPECT_EQ(in_limited_child(check(refused.get())), CHECK_REFUSED);
}

// The HAL's overload too (D-358): `scada-io --check` runs under the same
// RLIMIT_NPROC 1.
TEST_F(CheckMode, TheHalsCheckStartsNoThread) {
    const Fd valid = input(expanded_text(one_device(HAL_POINT)));
    const fs::path out_path = dir() / "nproc-hal-out";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd out(::open(out_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC,
                        OWNER_READ_WRITE));
    EXPECT_EQ(in_limited_child([&out, source = valid.get()] {
                  test::TestLines lines;
                  const test::TestHal hal(lines);
                  const std::vector<std::string_view> arguments{"--check"};
                  return run_check(
                      arguments, hal, &takes_drv_test,
                      {.input = source, .output = out.get(), .error = 2});
              }),
              CHECK_ACCEPTED);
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

// A main()'s argv, its program first, asked the same way (#545, D-360).
TEST(CheckArguments, AnArgvAsksTheSameWay) {
    const std::array<const char*, 2> check{"scada-drv", "--check"};
    const std::array<const char*, 3> later{"scada-drv", "--base-dir",
                                           "--check"};
    const std::array<const char*, 1> none{"scada-drv"};
    EXPECT_TRUE(argv_asks_for_check(check));
    EXPECT_FALSE(argv_asks_for_check(later));
    EXPECT_FALSE(argv_asks_for_check(none));
    EXPECT_FALSE(argv_asks_for_check({}));
}

}  // namespace
}  // namespace scada::driver
