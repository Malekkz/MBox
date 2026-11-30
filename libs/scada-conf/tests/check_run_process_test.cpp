// Stage 7's check run with real children (configuration schemas 13.1,
// conformance test 22 as far as it needs no real driver): a tree is
// validated, its expanded file is checked by the test checker installed as
// `scada-drv-modbus`, and what the checker does reaches the report. As root
// the checker runs as nobody, standing in for `scada-check`; otherwise as
// the caller (the test build). The checker's behaviour is the name of the
// tree's channel (tests/checker/test_checker_main.cpp).

#include "expand_cases.h"
#include "scada/common/result.h"
#include "scada/conf/check_output.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/confchild/check_user.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <sys/types.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;

// A database whose scada-check is nobody, for a root test.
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

// A valid tree of one Modbus channel named `mode`. The channel's name
// stands at drivers/modbus/<mode>.yaml:2:9.
void write_tree(const fs::path& root, std::string_view mode) {
    fs::create_directories(root / "templates");
    fs::create_directories(root / "drivers/modbus");
    std::ofstream(root / "system.yaml", std::ios::binary) << SYSTEM;
    std::ofstream(root / "areas.yaml", std::ios::binary)
        << "areas:\n  ps1: { description: Station }\n";
    std::ofstream(root / "templates/one.yaml", std::ios::binary)
        << "template: one\nprotocol: modbus\npoints:\n"
           "  - { name: state, address: { table: holding, register: 1, "
           "type: uint16 } }\n";
    std::ofstream(root / "drivers/modbus" / (std::string(mode) + ".yaml"),
                  std::ios::binary)
        << "channel:\n  name: " << mode
        << "\n  type: rtu\n  device: /dev/serial/by-path/platform-serial1\n"
           "  baud: 9600\ndevices:\n  - { name: ps1.d1, template: one, "
           "unit_id: 1 }\n";
}

// The test checker as CTest gives it.
fs::path checker() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_CONF_TEST_CHECKER");
    return path == nullptr ? fs::path() : fs::path(path);
}

class CheckRunProcess : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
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
        fs::copy_file(checker(), base_ / "bin" / "scada-drv-modbus");
    }

    // The report of the tree whose channel is `mode`, checked.
    Report checked(std::string_view mode, bool installed = true,
                   bool offline = false) {
        const fs::path root = base_ / std::string(mode);
        write_tree(root, mode);
        Result<Validation> validation =
            validate_and_expand(root, Users::offline());
        EXPECT_TRUE(validation.ok());
        if (!validation.ok()) {
            return {};
        }
        EXPECT_TRUE(passed(validation.value().report))
            << (validation.value().report.errors.empty()
                    ? std::string()
                    : format(validation.value().report.errors.front()));
        EXPECT_EQ(validation.value().expanded_files.size(), 1U);
        ProcessCheckRunner runner(
            {.executables = installed ? base_ / "bin" : base_ / "none",
             .check_dir = check_dir(),
             .users = &users_});
        run_checks(validation.value(), runner, offline);
        return validation.value().report;
    }

    [[nodiscard]] fs::path check_dir() const { return base_ / "check"; }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-check-");
    fs::path base_;
    NobodyDirectory users_;
};

// The warnings of `report` that a check gave: its codes and CW-1013, not
// validation's own.
std::vector<Diagnostic> check_warnings(const Report& report) {
    std::vector<Diagnostic> found;
    for (const Diagnostic& warning : report.warnings) {
        if ((warning.code >= CHECK_FIRST_FRAMEWORK_CODE &&
             warning.code <= CHECK_LAST_PROTOCOL_CODE) ||
            warning.code == CW_NOT_CHECKED) {
            found.push_back(warning);
        }
    }
    return found;
}

// The one error of `report`, or an empty one.
Diagnostic only_error(const Report& report) {
    EXPECT_EQ(report.errors.size(), 1U);
    return report.errors.empty() ? Diagnostic{} : report.errors.front();
}

void expect_cf1012(const Report& report, std::string_view reason) {
    const Diagnostic error = only_error(report);
    EXPECT_EQ(error.code, CF_CHECK_FAILED);
    EXPECT_NE(error.message.find(reason), std::string::npos) << error.message;
}

TEST_F(CheckRunProcess, ACheckThatAcceptsAddsNothing) {
    const Report report = checked("accept");
    EXPECT_TRUE(passed(report));
    EXPECT_TRUE(check_warnings(report).empty());
}

// Test 22: the check's codes and places reach the report as validation
// gives its own, notes included.
TEST_F(CheckRunProcess, ARefusalIsReportedAtThePlaceInTheTree) {
    const Report report = checked("refuse");
    const Diagnostic error = only_error(report);
    EXPECT_EQ(format(error),
              "drivers/modbus/refuse.yaml:2:9: error CF-650: no block plan "
              "for this channel\n  from template "
              "drivers/modbus/refuse.yaml:2:9 (point x)");
    const std::vector<Diagnostic> warnings = check_warnings(report);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(code_text(warnings.front()), "CW-650");
}

TEST_F(CheckRunProcess, AWarningOnlyPasses) {
    const Report report = checked("warn");
    EXPECT_TRUE(passed(report));
    const std::vector<Diagnostic> warnings = check_warnings(report);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(code_text(warnings.front()), "CW-641");
}

TEST_F(CheckRunProcess, DiagnosticsNotWrittenAreCounted) {
    const Report report = checked("more");
    EXPECT_EQ(report.errors.size(), 1U);
    EXPECT_EQ(report.error_count, 6U);
}

// Test 22: a check that crashes, exits 2 or breaks its format is CF-1012,
// and the caller keeps running.
TEST_F(CheckRunProcess, ACheckThatFailsIsCf1012) {
    expect_cf1012(checked("crash"), "it ended by signal 6");
    expect_cf1012(checked("exit2"), "exited with status 2");
    expect_cf1012(checked("status3"), "exited with status 3");
    expect_cf1012(checked("malformed"), "its output is refused: line 1");
    expect_cf1012(checked("liar"), "exit status 0 with an error line");
    expect_cf1012(checked("flood"), "it wrote more than 1048576 bytes");
    expect_cf1012(checked("elsewhere"), "not in the expanded file");
}

// Test 22: a check past its memory limit of 512 MiB is CF-1012. Not under
// a sanitizer, which sets no data limit (13.1).
#if !defined(SCADA_TEST_SANITIZER)
TEST_F(CheckRunProcess, ACheckPastItsMemoryLimitIsCf1012) {
    expect_cf1012(checked("memory"), "exited with status 3");
}
#endif

TEST_F(CheckRunProcess, ADriverNotInstalled) {
    Report report = checked("accept", false, true);
    EXPECT_TRUE(passed(report));
    const std::vector<Diagnostic> warnings = check_warnings(report);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_EQ(code_text(warnings.front()), "CW-1013");
    report = checked("accept", false, false);
    expect_cf1012(report, "the driver is not installed");
}

// The file of a check is written to the private directory and removed
// after it (13.1).
TEST_F(CheckRunProcess, TheCheckedFileIsRemoved) {
    EXPECT_TRUE(passed(checked("accept")));
    EXPECT_TRUE(passed(checked("accept")));
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
}

}  // namespace
}  // namespace scada::conf
