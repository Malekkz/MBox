// The check mode of a real driver executable (configuration schemas 13.1,
// conformance test 22; slice 8a-4, D-211), and of scada-io (D-358):
// `scada-drv-test --check` and `scada-io --check` run as stage 7 runs them, by
// scada-conf's own ProcessCheckRunner, as a child with the limits of 13.1 and
// the expanded file on descriptor 3. Not in a sanitizer build: no program built
// with a sanitizer runs as a check child (13.1, D-203); there the check runs in
// its unit tests' process.

#include "check_trace.h"
#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/check_output.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::test::driver_check_it {
namespace {

namespace fs = std::filesystem;
using scada::driver::test::one_device;

constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;

constexpr std::string_view CONFIG_ID =
    "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
// The unit ids the devices of a large tree take in turn.
constexpr std::size_t UNIT_IDS = 250;

constexpr std::string_view ONE_POINT =
    "          - { name: p, address: { table: holding, register: 1, type: "
    "uint16 } }\n";
// A device whose local time is in a zone the unit has: its file is read.
constexpr std::string_view A_ZONE =
    "        device_time: { zone: local, tz: Europe/Paris, trust: synced }\n";
constexpr std::string_view NO_ZONE =
    "        device_time: { zone: local, tz: Nowhere/Zone, trust: synced }\n";

// The check user, as root sees it here: nobody (a run as root, `sudo
// ctest`, drops to it as a release build drops to `scada-check`).
class NobodyDirectory final : public confchild::UserDirectory {
public:
    [[nodiscard]] Result<std::optional<confchild::ChildUser>> user(
        std::string_view name) const override {
        if (name != confchild::CHECK_USER) {
            return std::optional<confchild::ChildUser>{};
        }
        return std::optional<confchild::ChildUser>{
            confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID}};
    }
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view /*name*/) const override {
        return std::optional<gid_t>{};
    }
};

// `scada-drv-test` as CTest gives it.
fs::path drv_test() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_DRV_TEST_COMMAND");
    return path == nullptr ? fs::path() : fs::path(path);
}

// `scada-io` as CTest gives it.
fs::path io_executable() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_IO_COMMAND");
    return path == nullptr ? fs::path() : fs::path(path);
}

// The expanded file of `yaml` for `process`, as stage 7 writes it; for
// process io with the settings only io has (CS 13.3).
std::string expanded_text(std::string_view yaml,
                          std::string_view process = "drv-test") {
    std::optional<conf::ExpandedConfig> file =
        scada::driver::test::expanded_of(yaml);
    if (!file) {
        return {};
    }
    file->process = std::string(process);
    file->config_id = std::string(CONFIG_ID);
    file->config_hash.reset();
    // Each output's authority entry is placed, as the writer places it, in
    // the file the fixture parses the tree as (compile_fixture.h).
    for (conf::OutputAuthority& authority : file->authority) {
        authority.at.file = "drivers/modbus/c1.yaml";
        authority.at.line = 1;
        authority.at.column = 1;
    }
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    if (process == "io") {
        file->process_settings.scan_period = "10ms";
        file->process_settings.io_priority = "80";
    }
    EXPECT_TRUE(
        conf::resolve_process_settings(file->process_settings, file->process));
    const Result<std::string> text = conf::write_expanded_config(*file);
    EXPECT_TRUE(text.ok()) << text.status().message();
    return text.ok() ? text.value() : std::string();
}

// `count` devices, each with a local time in a zone no directory holds:
// one CF-641 each.
std::string devices_in_no_zone(std::size_t count) {
    std::string yaml = one_device(ONE_POINT, NO_ZONE);
    for (std::size_t device = 2; device <= count; ++device) {
        yaml += "      - name: d" + std::to_string(device) +
                "\n        unit_id: " + std::to_string(device % UNIT_IDS + 1) +
                "\n";
        yaml += NO_ZONE;
        yaml += "        points:\n";
        yaml += ONE_POINT;
    }
    return yaml;
}

// A tree for process io with a gpio channel and an iio channel, inputs
// only; `chip` names the gpio channel's chip.
std::string io_tree(std::string_view chip = "board") {
    std::string yaml =
        "channels:\n"
        "  - protocol: io\n"
        "    file: drivers/io/c1.yaml\n"
        "    channel: { name: c1, backend: gpio, chip: ";
    yaml += chip;
    yaml +=
        " }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        points:\n"
        "          - { name: button, address: { line: 3, direction: input } "
        "}\n"
        "  - protocol: io\n"
        "    file: drivers/io/c2.yaml\n"
        "    channel: { name: c2, backend: iio, device: adc0 }\n"
        "    devices:\n"
        "      - name: d2\n"
        "        points:\n"
        "          - { name: level, value_type: float64, address: { "
        "channel: in_voltage0, direction: input } }\n";
    return yaml;
}

std::vector<std::string> files_of(std::string_view text,
                                  std::string_view process = "drv-test") {
    const Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, process);
    if (!file.ok()) {
        return {};
    }
    const std::span<const std::string> names =
        file.value().tree.document.files();
    return {names.begin(), names.end()};
}

class StageSeven : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value() || drv_test().empty() ||
            io_executable().empty()) {
            FAIL() << "no temporary directory, scada-drv-test or scada-io";
        }
        base_ = temp_.value().path();
        // The check user reaches its executable through these directories,
        // as it does the install tree.
        fs::permissions(base_, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec |
                                   fs::perms::others_read |
                                   fs::perms::others_exec);
        fs::create_directories(base_ / "bin");
        // A copy, not a link: the check user may not enter the build tree.
        fs::copy_file(drv_test(), base_ / "bin" / "scada-drv-test");
        fs::copy_file(io_executable(), base_ / "bin" / "scada-io");
        const Result<std::string> lock = confchild::test_build_lock_file();
        ASSERT_TRUE(lock.ok());
        Result<std::unique_ptr<conf::ProcessCheckRunner>> runner =
            conf::ProcessCheckRunner::create({.executables = base_ / "bin",
                                              .check_dir = base_ / "check",
                                              .users = &users_,
                                              .host_lock = lock.value(),
                                              .allow_test_build = true});
        ASSERT_TRUE(runner.ok()) << runner.status().message();
        runner_ = std::move(runner).value();
    }

    conf::CheckRun check(std::string_view text,
                         std::string_view process = "drv-test") {
        return runner_->run({.process = process, .text = text});
    }
    [[nodiscard]] const conf::ProcessCheckRunner& runner() const {
        return *runner_;
    }

private:
    std::optional<scada::test::TempDirectory> temp_ =
        scada::test::TempDirectory::create("scada-drv-check-");
    fs::path base_;
    NobodyDirectory users_;
    std::unique_ptr<conf::ProcessCheckRunner> runner_;
};

TEST_F(StageSeven, AValidFileIsAccepted) {
    const conf::CheckRun run = check(expanded_text(one_device(ONE_POINT)));
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    EXPECT_EQ(run.exit_status, 0) << runner().last_errors();
    EXPECT_EQ(run.output, "");
}

// A refusal: exit 1, and the output read by scada-conf's strict parser,
// the code at its place.
TEST_F(StageSeven, ARefusalIsReadByTheParser) {
    const std::string text = expanded_text(one_device(ONE_POINT, NO_ZONE));
    const conf::CheckRun run = check(text);
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    ASSERT_EQ(run.exit_status, 1) << runner().last_errors();
    const conf::CheckParse parsed =
        conf::parse_check_output(run.output, run.exit_status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << run.output;
    ASSERT_EQ(parsed.output.diagnostics.size(), 1U);
    EXPECT_EQ(parsed.output.diagnostics.front().code, 641);
    EXPECT_NE(parsed.output.diagnostics.front().message.find("Nowhere/Zone"),
              std::string::npos);
}

// More errors than are written: `more` counts the rest, and the parser
// takes the whole output within its bounds.
TEST_F(StageSeven, TheOutputLimitPathEndsWithMore) {
    constexpr std::size_t DEVICES = 1200;
    const std::string text = expanded_text(devices_in_no_zone(DEVICES));
    const conf::CheckRun run = check(text);
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    ASSERT_EQ(run.exit_status, 1) << runner().last_errors();
    const conf::CheckParse parsed =
        conf::parse_check_output(run.output, run.exit_status, files_of(text));
    ASSERT_TRUE(parsed.ok) << parsed.reason;
    EXPECT_EQ(parsed.output.diagnostics.size() + parsed.output.not_written,
              DEVICES);
    EXPECT_GT(parsed.output.not_written, 0U);
}

// A file of another protocol, and one that does not load: exit 2, which
// the caller reports as CF-1012 (13.1); the reason is on standard error.
TEST_F(StageSeven, WhatTheCheckCannotRunOnIsExitTwo) {
    const conf::CheckRun broken = check("{\"format\": 1}");
    EXPECT_TRUE(broken.kind == conf::CheckRun::Kind::RAN &&
                broken.exit_status == 2)
        << broken.reason;
    EXPECT_NE(runner().last_errors().find("refused"), std::string::npos)
        << runner().last_errors();
}

// A simulator tree whose output line gives a `profile`, which B.3 refuses
// (CF-665 at stage 7; validation leaves it to this check, D-361).
std::string sim_output_with_profile() {
    return "channels:\n"
           "  - protocol: io\n"
           "    file: drivers/io/c1.yaml\n"
           "    channel: { name: c1, backend: simulator }\n"
           "    devices:\n"
           "      - name: d1\n"
           "        points:\n"
           "          - { name: lamp, access: rw, storage: volatile, address: "
           "{ line: 5, direction: output, at_start: hold, profile: { type: "
           "constant } } }\n"
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n";
}

// scada-io's check mode (D-358) on stage 7's runner: a gpio and an iio
// channel accepted where neither device exists, by process io.
TEST_F(StageSeven, IosValidTreeIsAccepted) {
    const conf::CheckRun run = check(expanded_text(io_tree(), "io"), "io");
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    EXPECT_EQ(run.exit_status, 0) << runner().last_errors();
    EXPECT_EQ(run.output, "");
}

// io's own code, read by scada-conf's parser: CF-666 for a chip named by
// number (B.1).
TEST_F(StageSeven, IosRefusalIsReadByTheParser) {
    const std::string text = expanded_text(io_tree("gpiochip0"), "io");
    const conf::CheckRun run = check(text, "io");
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    ASSERT_EQ(run.exit_status, 1) << runner().last_errors();
    const conf::CheckParse parsed = conf::parse_check_output(
        run.output, run.exit_status, files_of(text, "io"));
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << run.output;
    ASSERT_EQ(parsed.output.diagnostics.size(), 1U) << run.output;
    EXPECT_EQ(parsed.output.diagnostics.front().code, 666);
}

// The real `scada-io --check` gives CF-665 for a profile on an output, and
// scada-conf's parser reads it (B.3, B.5; #564, D-361).
TEST_F(StageSeven, IosProfileOnAnOutputIsCf665) {
    const std::string text = expanded_text(sim_output_with_profile(), "io");
    const conf::CheckRun run = check(text, "io");
    ASSERT_EQ(run.kind, conf::CheckRun::Kind::RAN) << run.reason;
    ASSERT_EQ(run.exit_status, 1) << runner().last_errors();
    const conf::CheckParse parsed = conf::parse_check_output(
        run.output, run.exit_status, files_of(text, "io"));
    ASSERT_TRUE(parsed.ok) << parsed.reason << "\n" << run.output;
    // The one error is CF-665; the simulator's CW-664 warning stands beside
    // it.
    std::vector<std::uint16_t> errors;
    for (const conf::Diagnostic& each : parsed.output.diagnostics) {
        if (each.severity == conf::Severity::ERROR) {
            errors.push_back(each.code);
        }
    }
    EXPECT_EQ(errors, std::vector<std::uint16_t>{665}) << run.output;
}

// Test 22's trace: the real check mode, traced from its first execve
// under the limits of 13.1 with an empty environment, makes no call outside
// its allowlist: no socket, no device, no write but to its standard output
// and error, no change to the file system, no shared memory, no ioctl, no
// second execve, no signal to another process, and no open under the store
// or /run/scada. A valid file, a refused one, the output-limit path and a
// file that cannot be read are each traced.
// Every violation of `traced`, one a line.
std::string violations_of(const TraceResult& traced) {
    std::string all;
    for (const std::string& violation : traced.violations) {
        all += violation + "\n";
    }
    return all;
}

struct TraceCase {
    std::string name;
    std::string text;
    int status;
};

// Test 22 runs as root only, and only its tracer does (D-418): the program
// traced runs as the check user. Where the tracer is not root it fails.
class CheckTrace : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
    }
};

// Why `credentials` (Uid, Gid and Groups of /proc/<pid>/status) are not
// the check user's, or nothing: its four uids and four gids one value, not
// root's, and no supplementary group.
std::string not_the_check_user(const std::string& credentials) {
    std::istringstream lines(credentials);
    std::string uid;
    std::string gid;
    std::string groups = "none";
    for (std::string line; std::getline(lines, line);) {
        std::istringstream fields(line);
        std::string name;
        fields >> name;
        std::vector<std::string> values;
        for (std::string value; fields >> value;) {
            values.push_back(value);
        }
        const bool one_value =
            values.size() == 4 &&
            std::ranges::all_of(values, [&](const std::string& value) {
                return value == values.front();
            });
        if (name == "Uid:") {
            uid = one_value ? values.front() : "mixed";
        } else if (name == "Gid:") {
            gid = one_value ? values.front() : "mixed";
        } else if (name == "Groups:") {
            groups = values.empty() ? "" : "some";
        }
    }
    if (uid.empty() || uid == "mixed" || uid == "0") {
        return "uid " + uid + " in:\n" + credentials;
    }
    if (gid.empty() || gid == "mixed" || gid == "0") {
        return "gid " + gid + " in:\n" + credentials;
    }
    if (!groups.empty()) {
        return "groups " + groups + " in:\n" + credentials;
    }
    return {};
}

// Why `traced` did not run as a contained child, or nothing: it made itself
// non-dumpable, was so at its end, and ran as the check user (D-418).
std::string not_a_contained_child(const TraceResult& traced) {
    if (!traced.undumpable) {
        return "no prctl PR_SET_DUMPABLE 0";
    }
    if (!traced.non_dumpable_at_exit) {
        return "dumpable at its end";
    }
    return not_the_check_user(traced.credentials);
}

// `scada-drv-modbus` and `scada-conf` as CTest gives them.
fs::path command_of(const char* variable) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv(variable);
    return path == nullptr ? fs::path() : fs::path(path);
}

// `scada-drv-test --check` traced on `one`: its exit, no call outside the
// allowlist, and a contained child.
void expect_drv_test_trace_clean(const TraceCase& one) {
    const TraceResult traced = trace_check(drv_test(), one.text);
    ASSERT_TRUE(traced.ran) << one.name << ": " << traced.failure;
    EXPECT_EQ(traced.exit_status, one.status) << one.name;
    EXPECT_TRUE(traced.violations.empty()) << one.name << ":\n"
                                           << violations_of(traced);
    EXPECT_GT(traced.calls, 0U) << one.name;
    // Its CPU limit's SIGXCPU must start no core_pattern helper (D-418).
    EXPECT_EQ(not_a_contained_child(traced), "") << one.name;
}

TEST_F(CheckTrace, TheCheckModeMakesOnlyAllowedCalls) {
    constexpr std::size_t DEVICES = 1200;
    const std::array<TraceCase, 4> cases{{
        {"valid", expanded_text(one_device(ONE_POINT)), 0},
        {"refused", expanded_text(one_device(ONE_POINT, NO_ZONE)), 1},
        {"output limit", expanded_text(devices_in_no_zone(DEVICES)), 1},
        {"broken", "{\"format\": 1}", 2},
    }};
    for (const TraceCase& one : cases) {
        expect_drv_test_trace_clean(one);
    }
}

// Each program that runs as a check or validation child is non-dumpable
// when it ends, whatever it was given, and ran as the check user (D-418):
// the Modbus driver's and scada-io's check modes (scada-drv-test's is
// above), and scada-conf's validation child.
TEST_F(CheckTrace, EachChildModeRunsNonDumpable) {
    const std::array<std::pair<std::string, TraceResult>, 3> runs{{
        {"scada-drv-modbus --check",
         trace_check(command_of("SCADA_DRV_MODBUS_COMMAND"),
                     "{\"format\": 1}")},
        {"scada-io --check", trace_check(io_executable(), "{\"format\": 1}")},
        {"scada-conf --validate-child",
         trace_command(
             {command_of("SCADA_CONF_COMMAND").string(), "--validate-child"})},
    }};
    for (const auto& [name, traced] : runs) {
        ASSERT_TRUE(traced.ran) << name << ": " << traced.failure;
        // Each refuses what it was given: it could not run.
        EXPECT_EQ(traced.exit_status, 2) << name << traced.error;
        EXPECT_EQ(not_a_contained_child(traced), "") << name;
    }
}

// The one prctl a check may make is PR_SET_DUMPABLE 0: any other is a
// violation, and is not taken for it (D-418).
TEST_F(CheckTrace, AnotherPrctlIsCaught) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* probe = std::getenv("SCADA_CHECK_TRACE_PROBE");
    ASSERT_NE(probe, nullptr);
    const TraceResult traced = trace_command({probe, "prctl"});
    ASSERT_TRUE(traced.ran) << traced.failure;
    EXPECT_EQ(traced.exit_status, 0);
    const std::string all = violations_of(traced);
    EXPECT_NE(all.find("prctl option"), std::string::npos) << all;
    EXPECT_FALSE(traced.undumpable);
}

// The tracer sees what it must refuse: a program that opens a socket,
// makes an ioctl and opens a file to write is caught at each.
TEST_F(CheckTrace, TheTracerCatchesWhatACheckMustNotDo) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* probe = std::getenv("SCADA_CHECK_TRACE_PROBE");
    ASSERT_NE(probe, nullptr);
    const TraceResult traced = trace_command({probe});
    ASSERT_TRUE(traced.ran) << traced.failure;
    const std::string all = violations_of(traced);
    EXPECT_GE(traced.violations.size(), 3U) << all;
    // A program that makes no such call stays dumpable: the observation of
    // a non-dumpable end is not true of every run (D-418).
    EXPECT_FALSE(traced.non_dumpable_at_exit);
    EXPECT_EQ(not_the_check_user(traced.credentials), "");
    EXPECT_NE(all.find("an open to write /dev/null"), std::string::npos) << all;
}

// The quieter ways the review of PR 260 (S1) found past a check of the
// path's text: each opens to read, or reads standard input, and each is
// caught on what it opened. The probe exits 0 only if what it tried
// worked, so a passing case had something to catch.
TEST_F(CheckTrace, AnOpenIsJudgedByItsDescriptorNotItsPath) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* probe = std::getenv("SCADA_CHECK_TRACE_PROBE");
    ASSERT_NE(probe, nullptr);
    const std::array<std::pair<std::string, std::string>, 6> cases{{
        {"double-slash", "not a regular file: /dev/null"},
        {"dot", "not a regular file: /dev/null"},
        {"from-root", "not a regular file: /"},
        {"proc-fd", "not a regular file: /dev/null"},
        {"sysfs", "an open of /sys/devices/system/cpu/online"},
        {"stdin", "a read of standard input"},
    }};
    for (const auto& [what, expected] : cases) {
        const TraceResult traced = trace_command({probe, what});
        ASSERT_TRUE(traced.ran) << what << ": " << traced.failure;
        EXPECT_EQ(traced.exit_status, 0) << what << ": the probe's try failed";
        const std::string all = violations_of(traced);
        EXPECT_NE(all.find(expected), std::string::npos) << what << ":\n"
                                                         << all;
    }
}

// A file named like a library the program needs, outside the loader's
// directories, is not one of its libraries (the delta review of PR 260,
// N1): a fake `libc.so.6` in a temporary directory is a violation.
TEST_F(CheckTrace, ALibrarysNameOutsideTheLoadersDirectoriesIsRefused) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* probe = std::getenv("SCADA_CHECK_TRACE_PROBE");
    ASSERT_NE(probe, nullptr);
    std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-check-fake-lib-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path fake = temp->path() / "libc.so.6";
    std::ofstream(fake, std::ios::binary) << "not a library";
    // The probe runs as the check user (D-418): it must be able to open it.
    fs::permissions(temp->path(), fs::perms::owner_all | fs::perms::group_read |
                                      fs::perms::group_exec |
                                      fs::perms::others_read |
                                      fs::perms::others_exec);
    fs::permissions(fake, fs::perms::owner_read | fs::perms::owner_write |
                              fs::perms::group_read | fs::perms::others_read);
    const TraceResult traced = trace_command({probe, "open", fake.string()});
    ASSERT_TRUE(traced.ran) << traced.failure;
    EXPECT_EQ(traced.exit_status, 0) << "the probe's open failed";
    const std::string all = violations_of(traced);
    std::error_code error;
    EXPECT_NE(
        all.find("an open of " + fs::weakly_canonical(fake, error).string()),
        std::string::npos)
        << all;
}

// The check itself opens nothing but what is allowed: the zone files, its
// libraries and the loader's cache (listed when it fails).
TEST_F(CheckTrace, TheCheckOpensOnlyAllowedFiles) {
    const TraceResult traced =
        trace_check(drv_test(), expanded_text(one_device(ONE_POINT, A_ZONE)));
    ASSERT_TRUE(traced.ran) << traced.failure;
    EXPECT_EQ(traced.exit_status, 0) << traced.error;
    std::string opened;
    for (const std::string& file : traced.opened) {
        opened += file + "\n";
    }
    EXPECT_TRUE(traced.violations.empty())
        << violations_of(traced) << "opened:\n"
        << opened;
    // The zone's file was read: the allowlist was tried.
    EXPECT_NE(opened.find("Paris"), std::string::npos) << opened;
}

// Each file `traced` opened under /dev or /sys, one a line.
std::string device_opens(const TraceResult& traced) {
    std::string found;
    for (const std::string& file : traced.opened) {
        if (file.starts_with("/dev/") || file.starts_with("/sys/")) {
            found += file + "\n";
        }
    }
    return found;
}

// `scada-io --check` traced on `one`: its exit, no call outside the
// allowlist, and no open under /dev or /sys.
void expect_io_trace_clean(const TraceCase& one) {
    const TraceResult traced = trace_check(io_executable(), one.text);
    ASSERT_TRUE(traced.ran) << one.name << ": " << traced.failure;
    EXPECT_EQ(traced.exit_status, one.status) << one.name << traced.error;
    EXPECT_TRUE(traced.violations.empty()) << one.name << ":\n"
                                           << violations_of(traced);
    EXPECT_GT(traced.calls, 0U) << one.name;
    EXPECT_EQ(not_a_contained_child(traced), "") << one.name;
    EXPECT_EQ(device_opens(traced), "") << one.name;
}

// scada-io's check (D-358) traced as test 22 traces a driver's, on a gpio
// and an iio channel: the allowlist holds, and nothing under /dev or /sys
// is opened, so the check never reaches the devices it describes.
TEST_F(CheckTrace, IosCheckOpensNoDevice) {
    const std::array<TraceCase, 3> cases{{
        {"valid", expanded_text(io_tree(), "io"), 0},
        {"refused", expanded_text(io_tree("gpiochip0"), "io"), 1},
        {"broken", "{\"format\": 1}", 2},
    }};
    for (const TraceCase& one : cases) {
        expect_io_trace_clean(one);
    }
}

}  // namespace
}  // namespace scada::test::driver_check_it
