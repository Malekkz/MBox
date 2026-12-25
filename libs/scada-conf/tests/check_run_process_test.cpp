// Stage 7's check run with real children (configuration schemas 13.1,
// conformance test 22 as far as it needs no real driver): a tree is
// validated, its expanded file is checked by the test checker installed as
// `scada-drv-modbus`, and what the checker does reaches the report. As root
// the checker runs as nobody, standing in for `scada-check`; otherwise as
// the caller (the test build). The checker's behaviour is the name of the
// tree's channel (tests/checker/test_checker_main.cpp).

#include "expand_cases.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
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

// A valid tree of one io channel named `mode` (its name ends `_io`), on the
// simulator, for process io: checked by `scada-io --check` (D-358). The
// channel's name stands at drivers/io/<mode>.yaml:1:18.
void write_io_tree(const fs::path& root, std::string_view mode) {
    fs::create_directories(root / "drivers/io");
    std::ofstream(root / "system.yaml", std::ios::binary) << SYSTEM;
    std::ofstream(root / "areas.yaml", std::ios::binary)
        << "areas:\n  ps1: { description: Station }\n";
    std::ofstream(root / "drivers/io" / (std::string(mode) + ".yaml"),
                  std::ios::binary)
        << "channel: { name: " << mode
        << ", backend: simulator }\ndevices:\n  - name: ps1.io\n"
           "    points:\n      - { name: level, address: { profile: { type: "
           "ramp } } }\n";
}

// The tree of `mode`: an io tree for a name that ends `_io`.
void write_tree_of(const fs::path& root, std::string_view mode) {
    if (mode.ends_with("_io")) {
        write_io_tree(root, mode);
    } else {
        write_tree(root, mode);
    }
}

// The host lock of the tests: a test build's own (libscada-confchild),
// given as the root lock too, so that a run as root (sudo ctest) takes the
// same file and never HOST_LOCK_FILE.
// Removed when the test process ends (the systems re-check of #240); the
// test processes that share it run one at a time (CTest's resource lock).
class LockRemover {
public:
    explicit LockRemover(std::string path) : path_(std::move(path)) {}
    ~LockRemover() {
        std::error_code error;
        // The file stays: unlinking a lock another process may be about
        // to take would let two hold "the" lock at once (the review of
        // #245). Its directory goes only if it is empty.
        // The fallback directory too, if it is now empty (the review of
        // #245); never $XDG_RUNTIME_DIR.
        if (path_.parent_path().filename().string().starts_with(
                "scada-check-")) {
            fs::remove(path_.parent_path(), error);
        }
    }
    LockRemover(const LockRemover&) = delete;
    LockRemover& operator=(const LockRemover&) = delete;
    LockRemover(LockRemover&&) = delete;
    LockRemover& operator=(LockRemover&&) = delete;

private:
    fs::path path_;
};

std::string test_lock_file() {
    const Result<std::string> lock = confchild::test_build_lock_file();
    if (!lock.ok()) {
        return {};
    }
    static const LockRemover REMOVER(lock.value());
    return lock.value();
}

// This boot's id, as the runner names its files with it.
std::string this_boot() {
    std::ifstream file("/proc/sys/kernel/random/boot_id");
    std::string text;
    std::getline(file, text);
    return text;
}

// True for the wait status of a process that exited 0.
bool exited_zero(int status) {
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// The name of the first check file of a runner in this process.
std::string first_file_name() {
    return "drv-modbus." + this_boot() + "." + std::to_string(::getpid()) +
           ".1.json";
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
        // The same checker as io's (it takes its process from its name).
        fs::copy_file(checker(), base_ / "bin" / "scada-io");
    }

    // The report of the tree whose channel is `mode`, checked.
    Report checked(
        std::string_view mode, bool installed = true, bool offline = false,
        std::chrono::milliseconds lock_wait = confchild::DEFAULT_LOCK_WAIT,
        const confchild::HostLock* held_lock = nullptr,
        std::vector<CheckedBuild>* builds = nullptr) {
        const fs::path root = base_ / std::string(mode);
        std::error_code error;
        if (!fs::exists(root, error)) {
            write_tree_of(root, mode);
        }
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
        Result<std::unique_ptr<ProcessCheckRunner>> runner =
            ProcessCheckRunner::create(
                {.executables = installed ? base_ / "bin" : base_ / "none",
                 .check_dir = check_dir(),
                 .users = &users_,
                 .host_lock = test_lock_file(),
                 .lock_wait = lock_wait,
                 .held_lock = held_lock,
                 .allow_test_build = true});
        EXPECT_TRUE(runner.ok()) << runner.status().message();
        if (!runner.ok()) {
            return {};
        }
        run_checks(validation.value(), *runner.value(), offline);
        if (builds != nullptr) {
            *builds = runner.value()->builds();
        }
        return validation.value().report;
    }

    // The report of `mode` checked here while a forked process checks it
    // too; `other` is the fork's wait status, -1 if it did not run.
    Report checked_twice_at_once(std::string_view mode, int& other) {
        other = -1;
        const pid_t pid = ::fork();
        if (pid == 0) {
            // The fork reports through its exit status only.
            ::_exit(passed(checked(mode)) ? 0 : 1);
        }
        Report report = checked(mode);
        if (pid > 0 && ::waitpid(pid, &other, 0) != pid) {
            other = -1;
        }
        return report;
    }

    [[nodiscard]] fs::path check_dir() const { return base_ / "check"; }
    [[nodiscard]] const fs::path& base() const { return base_; }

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
    expect_cf1012(checked("crash"), "its standard error is in the log");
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

// The build of the driver that checked (#259): the SHA-256 of the file
// that ran, by protocol; a changed executable is another build.
TEST_F(CheckRunProcess, TheBuildIsThatOfTheDriverThatRan) {
    const fs::path driver = base() / "bin" / "scada-drv-modbus";
    std::vector<CheckedBuild> first;
    EXPECT_TRUE(passed(checked("accept", true, false,
                               confchild::DEFAULT_LOCK_WAIT, nullptr, &first)));
    ASSERT_EQ(first.size(), 1U);
    EXPECT_EQ(first.front().protocol, "modbus");
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(driver.c_str(), O_RDONLY | O_CLOEXEC));
    const Result<std::string> expected = executable_build(file.get());
    ASSERT_TRUE(expected.ok());
    EXPECT_EQ(first.front().build, expected.value());
    // A byte after the program changes the file, not what it does.
    std::ofstream(driver, std::ios::binary | std::ios::app) << '\n';
    std::vector<CheckedBuild> second;
    EXPECT_TRUE(
        passed(checked("accept", true, false, confchild::DEFAULT_LOCK_WAIT,
                       nullptr, &second)));
    ASSERT_EQ(second.size(), 1U);
    EXPECT_EQ(second.front().protocol, "modbus");
    EXPECT_EQ(second.front().build.size(), 64U);
    EXPECT_NE(second.front().build, first.front().build);
}

// Process io is checked by `scada-io --check` (D-358): its codes reach the
// report at their place, its build is recorded under protocol `io`, and a
// missing scada-io is as a missing driver.
TEST_F(CheckRunProcess, AnIoTreeIsCheckedByScadaIo) {
    std::vector<CheckedBuild> builds;
    EXPECT_TRUE(
        passed(checked("accept_io", true, false, confchild::DEFAULT_LOCK_WAIT,
                       nullptr, &builds)));
    ASSERT_EQ(builds.size(), 1U);
    EXPECT_EQ(builds.front().protocol, "io");
    const Diagnostic error = only_error(checked("refuse_io"));
    EXPECT_EQ(code_text(error), "CF-650");
    EXPECT_EQ(error.location.file, "drivers/io/refuse_io.yaml");
    fs::remove(base() / "bin" / "scada-io");
    expect_cf1012(checked("accept_io"), "the driver is not installed");
}

// A check that did not run gives no build.
TEST_F(CheckRunProcess, ACheckThatDidNotRunHasNoBuild) {
    std::vector<CheckedBuild> builds{{.protocol = "x", .build = "y"}};
    static_cast<void>(checked("accept", false, true,
                              confchild::DEFAULT_LOCK_WAIT, nullptr, &builds));
    EXPECT_TRUE(builds.empty());
}

// The driver is opened O_NOFOLLOW (#259): a link in its place is not run.
TEST_F(CheckRunProcess, ALinkInThePlaceOfTheDriverIsCf1012) {
    const fs::path driver = base() / "bin" / "scada-drv-modbus";
    fs::rename(driver, base() / "bin" / "real");
    fs::create_symlink("real", driver);
    expect_cf1012(checked("accept"), "the driver executable is a link");
}

// A "#!" script cannot run from a close-on-exec descriptor (D-212): its
// interpreter would open a descriptor gone at exec. It ends CF-1012 at
// once, not a hang; the drivers are binaries.
TEST_F(CheckRunProcess, AScriptInThePlaceOfTheDriverIsCf1012) {
    const fs::path driver = base() / "bin" / "scada-drv-modbus";
    fs::remove(driver);
    std::ofstream(driver, std::ios::binary) << "#!/bin/sh\nexit 0\n";
    fs::permissions(driver, fs::perms::owner_all | fs::perms::group_read |
                                fs::perms::group_exec | fs::perms::others_read |
                                fs::perms::others_exec);
    expect_cf1012(checked("accept"), "it could not start");
}

// A FIFO in the driver's place is refused at once, not waited on for a
// writer while the command holds its locks (O_NONBLOCK); offline too, as it
// is not a missing driver. A hang here ends at CTest's timeout.
TEST_F(CheckRunProcess, AFifoInThePlaceOfTheDriverIsCf1012) {
    const fs::path driver = base() / "bin" / "scada-drv-modbus";
    fs::remove(driver);
    ASSERT_EQ(::mkfifo(driver.c_str(), S_IRWXU | S_IRWXG | S_IRWXO), 0);
    expect_cf1012(checked("accept", true, true),
                  "the driver executable is not a regular file");
    expect_cf1012(checked("accept"),
                  "the driver executable is not a regular file");
}

// A driver whose times change while its check runs has no build that can
// be trusted: CF-1012. The check file exists only after the digest and
// until after the last comparison, so a change made while it is there
// falls between the two. The checker lingers 300 ms.
TEST_F(CheckRunProcess, ADriverChangedDuringItsCheckIsCf1012) {
    const fs::path driver = base() / "bin" / "scada-drv-modbus";
    write_tree(base() / "linger", "linger");
    bool changed = false;
    std::thread changer([&] {
        constexpr auto LIMIT = std::chrono::seconds(10);
        constexpr auto STEP = std::chrono::milliseconds(1);
        const auto deadline = std::chrono::steady_clock::now() + LIMIT;
        while (std::chrono::steady_clock::now() < deadline) {
            std::error_code error;
            if (fs::exists(check_dir(), error) &&
                !fs::is_empty(check_dir(), error)) {
                // The epoch: mtime and, with it, ctime change.
                const std::array<timespec, 2> times{timespec{0, 0},
                                                    timespec{0, 0}};
                changed =
                    ::utimensat(AT_FDCWD, driver.c_str(), times.data(), 0) == 0;
                return;
            }
            std::this_thread::sleep_for(STEP);
        }
    });
    const Report report = checked("linger");
    changer.join();
    ASSERT_TRUE(changed);
    expect_cf1012(report, "the driver executable changed during its check");
}

// The file of a check is written to the private directory and removed
// after it (13.1), however the check ends.
TEST_F(CheckRunProcess, TheCheckedFileIsRemoved) {
    EXPECT_TRUE(passed(checked("accept")));
    EXPECT_TRUE(passed(checked("accept")));
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
    // Each told by its record, not only by not passing: a refusal and a
    // check that could not run both fail to pass (#523).
    expect_cf1012(checked("crash"), "it ended by signal 6");
    const Report refused = checked("refuse");
    EXPECT_FALSE(passed(refused));
    EXPECT_TRUE(format(only_error(refused))
                    .starts_with("drivers/modbus/refuse.yaml:2:9: error "
                                 "CF-650: no block plan for this channel"))
        << format(only_error(refused));
    expect_cf1012(checked("flood"), "it wrote more than 1048576 bytes");
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
}

// `check/` has 13.2's mode 2750 whatever the umask, made or found.
TEST_F(CheckRunProcess, TheCheckDirectoryHasItsModeWhateverTheUmask) {
    const mode_t before = ::umask(0);
    EXPECT_TRUE(passed(checked("accept")));
    ::umask(before);
    constexpr mode_t MODE = S_ISGID | S_IRWXU | S_IRGRP | S_IXGRP;
    struct stat status {};
    ASSERT_EQ(::stat(check_dir().c_str(), &status), 0);
    EXPECT_EQ(status.st_mode & ALLPERMS, MODE);
    fs::permissions(check_dir(), fs::perms::all);
    EXPECT_TRUE(passed(checked("accept")));
    ASSERT_EQ(::stat(check_dir().c_str(), &status), 0);
    EXPECT_EQ(status.st_mode & ALLPERMS, MODE);
}

// A link planted at the name of a check's file is removed as a name and
// never followed: the file it points to is not written.
TEST_F(CheckRunProcess, ALinkAtTheNameOfTheFileIsNotFollowed) {
    fs::create_directories(check_dir());
    const fs::path target = base() / "target";
    std::ofstream(target) << "kept";
    fs::create_symlink(target, check_dir() / first_file_name());
    EXPECT_TRUE(passed(checked("accept")));
    std::ifstream kept(target);
    std::string text;
    std::getline(kept, text);
    EXPECT_EQ(text, "kept");
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
}

// A directory at the name of a check's file is CF-1012, and is left.
TEST_F(CheckRunProcess, ADirectoryAtTheNameOfTheFileIsCf1012) {
    fs::create_directories(check_dir() / first_file_name() / "inner");
    expect_cf1012(checked("accept"), "the file to check could not be created");
    EXPECT_TRUE(fs::is_directory(check_dir() / first_file_name() / "inner"));
}

// A link in the place of `check/` is refused, not followed.
TEST_F(CheckRunProcess, ALinkInThePlaceOfTheCheckDirectoryIsCf1012) {
    const fs::path elsewhere = base() / "elsewhere";
    fs::create_directories(elsewhere);
    fs::create_directory_symlink(elsewhere, check_dir());
    expect_cf1012(checked("accept"), "the check directory is not a directory");
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(elsewhere, error));
}

// Descriptor 3 is read-only, and its file cannot be opened again for
// writing (RLIMIT_FSIZE 0 does not stop a write within the file's size).
TEST_F(CheckRunProcess, TheInputCannotBeWritten) {
    const Report report = checked("rewrite");
    EXPECT_TRUE(passed(report))
        << (report.errors.empty() ? std::string()
                                  : format(report.errors.front()));
}

// Two processes check at once on one `check/` (13.1, the host lock): each
// file has its name, the children run one at a time, both pass.
TEST_F(CheckRunProcess, TwoProcessesCheckAtOnceOnOneDirectory) {
    // The tree first, so that the two do not write it at once.
    EXPECT_TRUE(passed(checked("accept")));
    constexpr std::chrono::milliseconds LINGER{300};
    write_tree(base() / "linger", "linger");
    const auto start = std::chrono::steady_clock::now();
    int other = -1;
    const Report report = checked_twice_at_once("linger", other);
    EXPECT_GE(std::chrono::steady_clock::now() - start, 2 * LINGER);
    EXPECT_TRUE(passed(report));
    EXPECT_TRUE(exited_zero(other)) << other;
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
}

// A check that cannot take the host lock in time is CF-1012 "another check
// is running", not a fault of the driver.
TEST_F(CheckRunProcess, AHostLockHeldElsewhereIsCf1012) {
    constexpr std::chrono::milliseconds WAIT{200};
    // Held here through a descriptor of its own, as by another process,
    // waiting a bound for a test process that may hold it for a moment.
    const Result<confchild::HostLock> held =
        confchild::take_host_lock(test_lock_file(), std::chrono::seconds(1));
    ASSERT_TRUE(held.ok()) << held.status().message();
    const Report report = checked("accept", true, false, WAIT);
    expect_cf1012(report,
                  "protocol modbus: the check could not run: it could not "
                  "start: another check is running");
    EXPECT_EQ(only_error(report).message.find("standard error"),
              std::string::npos);
    std::error_code error;
    EXPECT_TRUE(fs::is_empty(check_dir(), error));
}

// A pid that no longer runs: a child of this test, reaped.
pid_t gone_pid() {
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(0);
    }
    int status = 0;
    static_cast<void>(::waitpid(child, &status, 0));
    return child;
}

// Under the host lock, before a check, the files of runs that are gone are
// removed (the review of #240): another boot's, and a pid of this boot
// that no longer runs. A live run's file, a directory and another name are
// kept.
TEST_F(CheckRunProcess, TheFilesOfRunsThatAreGoneAreRemoved) {
    fs::create_directories(check_dir());
    const std::string boot = this_boot();
    // Pid 1 runs as long as the system does.
    const std::vector<std::string> removed = {
        "drv-modbus." + boot + "." + std::to_string(gone_pid()) + ".3.json",
        "drv-modbus.00000000-0000-0000-0000-000000000000." +
            std::to_string(::getpid()) + ".4.json"};
    const std::vector<std::string> kept = {"drv-modbus." + boot + ".1.5.json",
                                           "notes.txt"};
    const std::string directory = "drv-modbus." + boot + ".1.6.json.d";
    for (const std::vector<std::string>* names : {&removed, &kept}) {
        for (const std::string& name : *names) {
            std::ofstream(check_dir() / name) << "x";
        }
    }
    fs::create_directory(check_dir() / directory);
    EXPECT_TRUE(passed(checked("accept")));
    for (const std::string& name : removed) {
        EXPECT_FALSE(fs::exists(check_dir() / name)) << name;
    }
    for (const std::string& name : kept) {
        EXPECT_TRUE(fs::exists(check_dir() / name)) << name;
    }
    EXPECT_TRUE(fs::is_directory(check_dir() / directory));
}

// A caller that is not root may run the checks as itself only where a test
// build is allowed; elsewhere `create` refuses it once, before any check
// (the review of #240). Root runs them dropped either way.
TEST(CheckRunCaller, ANonRootCallerNeedsATestBuild) {
    EXPECT_TRUE(
        caller_may_check(confchild::Drop::CALLER_TEST_BUILD, true).ok());
    const Status refused =
        caller_may_check(confchild::Drop::CALLER_TEST_BUILD, false);
    EXPECT_EQ(refused.code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(refused.message(),
              "scada-conf validation with checks must run as root");
    EXPECT_TRUE(caller_may_check(confchild::Drop::TO_CHECK_USER, false).ok());
}

// `create` as this caller, without a test build: refused if it is not
// root, before any check.
TEST(CheckRunCaller, CreateRefusesANonRootCallerWithoutATestBuild) {
    const Result<std::unique_ptr<ProcessCheckRunner>> runner =
        ProcessCheckRunner::create({.executables = "/nonexistent",
                                    .check_dir = "/nonexistent/check",
                                    .users = nullptr,
                                    .host_lock = test_lock_file(),
                                    .allow_test_build = false});
    if (::geteuid() == 0) {
        EXPECT_TRUE(runner.ok()) << runner.status().message();
    } else {
        EXPECT_EQ(runner.status().code(), StatusCode::FAILED_PRECONDITION);
    }
}

// A test build takes its own lock file, never HOST_LOCK_FILE (the review
// of #240): the file exists, the caller's, after a check.
TEST_F(CheckRunProcess, ATestBuildTakesItsOwnLock) {
    EXPECT_TRUE(passed(checked("accept")));
    struct stat status {};
    ASSERT_EQ(::stat(test_lock_file().c_str(), &status), 0);
    EXPECT_EQ(status.st_uid, ::geteuid());
}

// A lock the caller holds for validation and the checks covers every
// check: the runner takes none, so a wait of 0 still passes, where taking
// the lock a second time would refuse (the review of 102c-5). One that is
// not held is refused.
TEST_F(CheckRunProcess, ALockTheCallerHoldsCoversTheChecks) {
    Result<confchild::HostLock> held =
        confchild::take_host_lock(test_lock_file(), std::chrono::seconds(1));
    ASSERT_TRUE(held.ok()) << held.status().message();
    EXPECT_TRUE(passed(checked("accept", true, false,
                               std::chrono::milliseconds(0), &held.value())));
    const confchild::HostLock none;
    expect_cf1012(
        checked("accept", true, false, std::chrono::milliseconds(0), &none),
        "the host lock is not held");
}

}  // namespace
}  // namespace scada::conf
