// Stage 7's second part with a runner that answers from a table
// (configuration schemas 13.1): how each way a check ends reaches the
// report, and the limits the build sets.

#include "scada/conf/check_run.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/validate.h"
#include "scada/conf/validation_child.h"
#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

// Answers each process from `runs`; records what it was asked.
class TableRunner final : public CheckRunner {
public:
    explicit TableRunner(std::map<std::string, CheckRun> runs)
        : runs_(std::move(runs)) {}

    [[nodiscard]] CheckRun run(const CheckRequest& request) override {
        asked_.emplace_back(request.process);
        texts_.emplace_back(request.text);
        return runs_.at(std::string(request.process));
    }

    [[nodiscard]] const std::vector<std::string>& asked() const {
        return asked_;
    }
    [[nodiscard]] const std::vector<std::string>& texts() const {
        return texts_;
    }

private:
    std::map<std::string, CheckRun> runs_;
    std::vector<std::string> asked_;
    std::vector<std::string> texts_;
};

CheckRun ran(int status, std::string output = {}) {
    CheckRun run;
    run.kind = CheckRun::Kind::RAN;
    run.exit_status = status;
    run.output = std::move(output);
    return run;
}

CheckRun kind(CheckRun::Kind which, std::string reason = {}) {
    CheckRun run;
    run.kind = which;
    run.reason = std::move(reason);
    return run;
}

Validation with_files(const std::vector<std::string>& processes) {
    Validation validation;
    for (const std::string& process : processes) {
        validation.expanded_files.push_back(
            ExpandedFile{.process = process,
                         .text = "text of " + process,
                         .files = {"drivers/modbus/line1.yaml"}});
    }
    return validation;
}

Report checked(const CheckRun& run, bool offline = false) {
    Validation validation = with_files({"drv-modbus"});
    TableRunner runner({{"drv-modbus", run}});
    run_checks(validation, runner, offline);
    return validation.report;
}

// The one diagnostic of `list`, or an empty one.
Diagnostic only(const std::vector<Diagnostic>& list) {
    EXPECT_EQ(list.size(), 1U);
    return list.empty() ? Diagnostic{} : list.front();
}

// A warning of validation itself, before the check.
constexpr std::uint16_t EARLIER_CODE = 510;

constexpr std::string_view ERROR_LINE =
    "CF-650\tdrivers/modbus/line1.yaml\t2\t9\tno block plan\n";

TEST(CheckRun, ACheckThatAcceptsAddsNothing) {
    const Report report = checked(ran(0));
    EXPECT_TRUE(passed(report));
    EXPECT_TRUE(report.errors.empty());
    EXPECT_TRUE(report.warnings.empty());
}

TEST(CheckRun, ARefusalReachesTheReportAtItsPlace) {
    const Report report = checked(ran(1, std::string(ERROR_LINE)));
    EXPECT_FALSE(passed(report));
    const Diagnostic error = only(report.errors);
    EXPECT_EQ(error.code, 650);
    EXPECT_EQ(error.location, (Location{.file = "drivers/modbus/line1.yaml",
                                        .line = 2,
                                        .column = 9}));
    EXPECT_EQ(error.message, "no block plan");
}

TEST(CheckRun, NotWrittenDiagnosticsAreCounted) {
    Report report = checked(ran(1, std::string(ERROR_LINE) + "more\t4\n"));
    EXPECT_EQ(report.errors.size(), 1U);
    EXPECT_EQ(report.error_count, 5U);
    report = checked(ran(0, "CW-641\t\t0\t0\tw\nmore\t2\n"));
    EXPECT_TRUE(passed(report));
    EXPECT_EQ(report.warning_count, 3U);
}

// Each way a check fails is CF-1012 for its protocol, at system.yaml.
TEST(CheckRun, EveryFailureIsCf1012) {
    struct Case {
        CheckRun run;
        std::string_view reason;
    };
    for (const Case& failing : {
             Case{.run = ran(2), .reason = "exited with status 2"},
             Case{.run = ran(3), .reason = "exited with status 3"},
             Case{.run = ran(-1), .reason = "exited with status -1"},
             Case{.run = ran(0, std::string(ERROR_LINE)),
                  .reason = "exit status 0 with an error line"},
             Case{.run = ran(1), .reason = "exit status 1 without an error"},
             Case{.run = ran(1, "CF-650 no tabs\n"),
                  .reason = "its output is refused: line 1"},
             Case{.run = kind(CheckRun::Kind::FAILED, "it ended by signal 6"),
                  .reason = "it ended by signal 6"},
         }) {
        const Report report = checked(failing.run);
        const Diagnostic error = only(report.errors);
        EXPECT_EQ(error.code, CF_CHECK_FAILED);
        EXPECT_EQ(error.location.file, "system.yaml");
        EXPECT_NE(error.message.find("protocol modbus: the check could not "
                                     "run: "),
                  std::string::npos)
            << error.message;
        EXPECT_NE(error.message.find(failing.reason), std::string::npos)
            << error.message;
    }
}

// Exit 2 is CF-1012 even when the check wrote diagnostics.
TEST(CheckRun, ExitTwoIgnoresWhatWasWritten) {
    const Report report = checked(ran(2, std::string(ERROR_LINE)));
    EXPECT_EQ(only(report.errors).code, CF_CHECK_FAILED);
}

TEST(CheckRun, ADriverNotInstalledIsCw1013OfflineAndCf1012OnTheUnit) {
    Report report = checked(kind(CheckRun::Kind::NOT_INSTALLED), true);
    EXPECT_TRUE(passed(report));
    const Diagnostic warning = only(report.warnings);
    EXPECT_EQ(warning.code, CW_NOT_CHECKED);
    EXPECT_EQ(warning.message,
              "protocol modbus: not checked (driver not installed)");
    report = checked(kind(CheckRun::Kind::NOT_INSTALLED), false);
    EXPECT_EQ(only(report.errors).code, CF_CHECK_FAILED);
}

// Every protocol is checked whatever another gave, each with its own file.
TEST(CheckRun, EveryProtocolIsChecked) {
    Validation validation = with_files({"drv-modbus", "io"});
    TableRunner runner({{"drv-modbus", kind(CheckRun::Kind::FAILED, "x")},
                        {"io", ran(1, std::string(ERROR_LINE))}});
    run_checks(validation, runner, false);
    EXPECT_EQ(runner.asked(), (std::vector<std::string>{"drv-modbus", "io"}));
    EXPECT_EQ(runner.texts(),
              (std::vector<std::string>{"text of drv-modbus", "text of io"}));
    EXPECT_EQ(validation.report.error_count, 2U);
}

// What validation found before stays: the check's diagnostics are added.
TEST(CheckRun, TheReportKeepsWhatItHad) {
    Validation validation = with_files({"drv-modbus"});
    validation.report.warnings.push_back(
        Diagnostic{.severity = Severity::WARNING,
                   .code = EARLIER_CODE,
                   .location = {},
                   .message = "earlier",
                   .notes = {}});
    validation.report.warning_count = 1;
    TableRunner runner({{"drv-modbus", ran(1, std::string(ERROR_LINE))}});
    run_checks(validation, runner, false);
    EXPECT_EQ(validation.report.warning_count, 1U);
    EXPECT_EQ(validation.report.error_count, 1U);
}

TEST(CheckRun, NoExpandedFilesNoCheck) {
    Validation validation;
    TableRunner runner({});
    run_checks(validation, runner, false);
    EXPECT_TRUE(runner.asked().empty());
}

// 13.1's limits, and the one the build may change (D-203): RLIMIT_FSIZE 0
// in every build, 512 MiB of data but in a sanitizer build.
// The expanded files a validation in the child wrote (D-205), checked from
// their directory (102d): each read once, as it is, in the order given.
class ChecksFromFiles : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        base_ = temp_.value().path();
        std::filesystem::create_directory(base_ / "expanded");
    }

    void write(const std::string& process, const std::string& text) {
        std::ofstream(base_ / "expanded" / (process + ".json"),
                      std::ios::binary)
            << text;
    }

    [[nodiscard]] std::filesystem::path expanded() const {
        return base_ / "expanded";
    }

    Status check(Report& report, TableRunner& runner,
                 const std::vector<std::string>& processes) {
        std::vector<ReceivedExpanded> files;
        files.reserve(processes.size());
        for (const std::string& process : processes) {
            files.push_back(ReceivedExpanded{
                .process = process, .files = {"drivers/modbus/line1.yaml"}});
        }
        constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd dir(::open(base_.c_str(), FLAGS));
        EXPECT_TRUE(dir.valid());
        return run_checks_from(report, dir.get(), files, runner, false);
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-checks-from-");
    std::filesystem::path base_;
};

TEST_F(ChecksFromFiles, EachFileIsCheckedAsItIs) {
    write("io", "text of io");
    write("drv-modbus", "text of drv-modbus");
    TableRunner runner(
        {{"io", ran(0)}, {"drv-modbus", ran(1, std::string(ERROR_LINE))}});
    Report report;
    ASSERT_TRUE(check(report, runner, {"drv-modbus", "io"}).ok());
    EXPECT_EQ(runner.asked(), (std::vector<std::string>{"drv-modbus", "io"}));
    EXPECT_EQ(runner.texts(),
              (std::vector<std::string>{"text of drv-modbus", "text of io"}));
    EXPECT_EQ(format(only(report.errors)),
              "drivers/modbus/line1.yaml:2:9: error CF-650: no block plan");
}

// A file root cannot read is root's failure: no CF-1012, nothing for the
// files after it, what the checks before it found kept.
TEST_F(ChecksFromFiles, AFileThatCannotBeReadIsAnError) {
    write("drv-modbus", "text of drv-modbus");
    TableRunner runner(
        {{"drv-modbus", ran(1, std::string(ERROR_LINE))}, {"io", ran(0)}});
    Report report;
    const Status status = check(report, runner, {"drv-modbus", "io"});
    EXPECT_EQ(status.code(), StatusCode::IO_ERROR);
    EXPECT_EQ(runner.asked(), std::vector<std::string>{"drv-modbus"});
    EXPECT_EQ(report.errors.size(), 1U);
}

TEST_F(ChecksFromFiles, ALinkIsNotFollowed) {
    write("other", "text");
    std::filesystem::create_symlink("other.json", expanded() / "io.json");
    TableRunner runner({{"io", ran(0)}});
    Report report;
    EXPECT_EQ(check(report, runner, {"io"}).code(), StatusCode::IO_ERROR);
    EXPECT_TRUE(runner.asked().empty());
}

// One byte over 64 MiB is refused before it is read (a sparse file).
TEST_F(ChecksFromFiles, AFileOverItsLimitIsNotRead) {
    write("io", "");
    std::filesystem::resize_file(expanded() / "io.json",
                                 EXPANDED_MAX_BYTES + 1);
    TableRunner runner({{"io", ran(0)}});
    Report report;
    EXPECT_EQ(check(report, runner, {"io"}).code(), StatusCode::OUT_OF_RANGE);
    EXPECT_TRUE(runner.asked().empty());
}

TEST(CheckRun, TheLimitsOfTheBuild) {
    const CheckLimits limits = check_limits();
    EXPECT_EQ(limits.cpu_seconds, 10U);
    EXPECT_EQ(limits.open_files, 16U);
    EXPECT_EQ(limits.wall_seconds, 30U);
    EXPECT_EQ(limits.output_bytes, CHECK_OUTPUT_MAX_BYTES);
    EXPECT_EQ(limits.error_bytes, std::uint64_t{64} << 10U);
#if defined(SCADA_TEST_SANITIZER)
    EXPECT_EQ(limits.data_bytes, 0U);
    EXPECT_EQ(limits.file_bytes, 0U);
#else
    EXPECT_EQ(limits.data_bytes, std::uint64_t{512} << 20U);
    EXPECT_EQ(limits.file_bytes, 0U);
#endif
}

// The build of an executable (#259): SHA-256 of its bytes, as the vectors
// of the standard give it, in lowercase hexadecimal.
class ExecutableBuild : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        dir_ = temp_.value().path();
    }

    // `text` as a file, opened as the runner opens a driver.
    Fd file_with(const std::string& text) {
        const std::filesystem::path path = dir_ / "scada-drv-x";
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    }

    [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-build-");
    std::filesystem::path dir_;
};

TEST_F(ExecutableBuild, IsTheSha256OfTheBytes) {
    Result<std::string> build = executable_build(file_with("").get());
    ASSERT_TRUE(build.ok());
    EXPECT_EQ(
        build.value(),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    build = executable_build(file_with("abc").get());
    ASSERT_TRUE(build.ok());
    EXPECT_EQ(
        build.value(),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

// Past one read block of 64 KiB, and one byte apart: another build.
TEST_F(ExecutableBuild, OneByteChangedIsAnotherBuild) {
    constexpr std::size_t SIZE = std::size_t{200} * 1024;
    std::string text(SIZE, 'x');
    const Result<std::string> first = executable_build(file_with(text).get());
    text.back() = 'y';
    const Result<std::string> second = executable_build(file_with(text).get());
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    EXPECT_EQ(first.value().size(), 64U);
    EXPECT_NE(first.value(), second.value());
}

TEST_F(ExecutableBuild, TheDescriptorsOffsetIsNotMoved) {
    const Fd file = file_with("abc");
    ASSERT_EQ(::lseek(file.get(), 1, SEEK_SET), 1);
    const Result<std::string> build = executable_build(file.get());
    ASSERT_TRUE(build.ok());
    EXPECT_EQ(
        build.value(),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(::lseek(file.get(), 0, SEEK_CUR), 1);
}

// The bound is checked before reading: a sparse file one byte past it is
// refused without its 256 MiB being read.
TEST_F(ExecutableBuild, ASparseFileJustOverTheBoundIsRefused) {
    const Fd file = file_with("");
    std::error_code error;
    std::filesystem::resize_file(dir() / "scada-drv-x",
                                 MAX_EXECUTABLE_BYTES + 1, error);
    ASSERT_FALSE(error) << error.message();
    EXPECT_EQ(executable_build(file.get()).status().code(),
              StatusCode::OUT_OF_RANGE);
}

TEST_F(ExecutableBuild, OnlyARegularFileHasABuild) {
    EXPECT_EQ(executable_build(-1).status().code(), StatusCode::IO_ERROR);
    std::array<int, 2> ends{-1, -1};
    ASSERT_EQ(::pipe2(ends.data(), O_CLOEXEC), 0);
    const Fd read_end(ends[0]);
    const Fd write_end(ends[1]);
    EXPECT_EQ(executable_build(read_end.get()).status().code(),
              StatusCode::FAILED_PRECONDITION);
}

}  // namespace
}  // namespace scada::conf
