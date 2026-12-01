// Stage 7's check run as root (`sudo ctest --preset root`; configuration
// schemas 13.1, conformance test 22): the check runs as the check user,
// never as root, and a check user that is missing, or has uid 0, gid 0 or
// the gid of `scada`, is CF-1012 for every protocol with no checker run.
// The check user is nobody here, given by a database of the test.

#include "expand_cases.h"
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

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;
constexpr gid_t SCADA_GID = 980;

// A database with the given check user and a group scada.
class Directory final : public confchild::UserDirectory {
public:
    explicit Directory(std::optional<confchild::ChildUser> user)
        : user_(user) {}

    [[nodiscard]] Result<std::optional<confchild::ChildUser>> user(
        std::string_view name) const override {
        return name == confchild::CHECK_USER
                   ? user_
                   : std::optional<confchild::ChildUser>{};
    }
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view name) const override {
        return name == confchild::SCADA_GROUP ? std::optional<gid_t>{SCADA_GID}
                                              : std::optional<gid_t>{};
    }

private:
    std::optional<confchild::ChildUser> user_;
};

class CheckRunRoot : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        base_ = temp_.value().path();
        fs::permissions(base_, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec |
                                   fs::perms::others_read |
                                   fs::perms::others_exec);
        fs::create_directories(base_ / "bin");
        // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
        const char* checker = std::getenv("SCADA_CONF_TEST_CHECKER");
        ASSERT_NE(checker, nullptr);
        // A copy, not a link: the check user may not enter the build tree.
        fs::copy_file(checker, base_ / "bin" / "scada-drv-modbus");
        // A tree whose check reports who it ran as.
        const fs::path root = base_ / "tree";
        fs::create_directories(root / "templates");
        fs::create_directories(root / "drivers/modbus");
        std::ofstream(root / "system.yaml", std::ios::binary) << SYSTEM;
        std::ofstream(root / "areas.yaml", std::ios::binary)
            << "areas:\n  ps1: { description: Station }\n";
        std::ofstream(root / "templates/one.yaml", std::ios::binary)
            << "template: one\nprotocol: modbus\npoints:\n"
               "  - { name: state, address: { table: holding, register: 1, "
               "type: uint16 } }\n";
        std::ofstream(root / "drivers/modbus/identity.yaml", std::ios::binary)
            << "channel:\n  name: identity\n  type: rtu\n"
               "  device: /dev/serial/by-path/platform-serial1\n"
               "  baud: 9600\ndevices:\n  - { name: ps1.d1, template: one, "
               "unit_id: 1 }\n";
    }

    // The report of the tree checked with `user` as scada-check.
    Report checked(std::optional<confchild::ChildUser> user) {
        Result<Validation> validation =
            validate_and_expand(base_ / "tree", Users::offline());
        EXPECT_TRUE(validation.ok());
        if (!validation.ok()) {
            return {};
        }
        const Directory directory(user);
        // One fixed lock for every root test (the review of #245): the
        // test build's file of root, never HOST_LOCK_FILE.
        Result<std::unique_ptr<ProcessCheckRunner>> runner =
            ProcessCheckRunner::create({.executables = base_ / "bin",
                                        .check_dir = check_dir(),
                                        .users = &directory,
                                        .host_lock = shared_lock()});
        EXPECT_TRUE(runner.ok()) << runner.status().message();
        if (!runner.ok()) {
            return {};
        }
        EXPECT_FALSE(runner.value()->test_build());
        run_checks(validation.value(), *runner.value(), false);
        return validation.value().report;
    }

    [[nodiscard]] fs::path check_dir() const { return base_ / "check"; }
    [[nodiscard]] const fs::path& base() const { return base_; }
    // In a directory `create` makes, as it makes `/run/scada`; for the tests
    // of that directory only, which run no check.
    [[nodiscard]] fs::path lock_file() const {
        return base_ / "run" / "check.lock";
    }

    // The one lock file of the root tests, removed with its directory when
    // the process ends.
    static std::string shared_lock() {
        const Result<std::string> lock = confchild::test_build_lock_file();
        if (!lock.ok()) {
            return {};
        }
        class Remover {
        public:
            explicit Remover(fs::path lock) : path_(std::move(lock)) {}
            Remover(const Remover&) = delete;
            Remover& operator=(const Remover&) = delete;
            Remover(Remover&&) = delete;
            Remover& operator=(Remover&&) = delete;
            ~Remover() {
                // The file stays (the review of #245): unlinking a lock
                // another process may take would let two hold it at once.
                std::error_code error;
                fs::remove(path_.parent_path(), error);  // only if empty
            }

        private:
            fs::path path_;
        };
        static const Remover REMOVER(lock.value());
        return lock.value();
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-check-root-");
    fs::path base_;
};

TEST_F(CheckRunRoot, TheCheckRunsAsTheCheckUser) {
    const Report report =
        checked(confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID});
    EXPECT_TRUE(passed(report));
    bool found = false;
    for (const Diagnostic& warning : report.warnings) {
        if (warning.code == CHECK_FIRST_FRAMEWORK_CODE) {
            EXPECT_EQ(warning.message, "uid=65534:65534 gid=65534:65534");
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

// `check/` is root's, group the check user's, mode 2750 (13.2), and empty
// after the check.
TEST_F(CheckRunRoot, TheCheckDirectoryIsRootsWithTheCheckGroup) {
    EXPECT_TRUE(passed(
        checked(confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID})));
    struct stat status {};
    ASSERT_EQ(::stat(check_dir().c_str(), &status), 0);
    EXPECT_EQ(status.st_uid, 0U);
    EXPECT_EQ(status.st_gid, NOBODY_GID);
    EXPECT_EQ(status.st_mode & ALLPERMS, S_ISGID | S_IRWXU | S_IRGRP | S_IXGRP);
    EXPECT_TRUE(fs::is_empty(check_dir()));
}

// As root, the directory of the host lock is made if missing: 0755, root's,
// whatever the umask (the review of #240; `/run/scada`).
TEST_F(CheckRunRoot, TheDirectoryOfTheHostLockIsMade) {
    const Directory directory(
        confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID});
    const mode_t before = ::umask(S_IRWXG | S_IRWXO);
    const Result<std::unique_ptr<ProcessCheckRunner>> runner =
        ProcessCheckRunner::create({.executables = base() / "bin",
                                    .check_dir = check_dir(),
                                    .users = &directory,
                                    .host_lock = lock_file().string()});
    ::umask(before);
    ASSERT_TRUE(runner.ok()) << runner.status().message();
    struct stat status {};
    ASSERT_EQ(::stat(lock_file().parent_path().c_str(), &status), 0);
    EXPECT_EQ(status.st_uid, 0U);
    EXPECT_EQ(status.st_gid, 0U);
    EXPECT_EQ(status.st_mode & ALLPERMS,
              S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
}

// An existing directory of the host lock must be root's alone: one that
// another user may write, of another owner, or a link is refused before
// any check, with a reason that names it (the systems re-check of #240,
// the review of #245).
class CheckRunLockDir : public CheckRunRoot {
protected:
    void SetUp() override {
        CheckRunRoot::SetUp();
        fs::create_directories(dir());
        fs::permissions(dir(), ROOT_ONLY);
    }
    [[nodiscard]] fs::path dir() const { return lock_file().parent_path(); }
    // The code of `create`, and its reason in `reason_`.
    StatusCode created() {
        reason_.clear();
        return ProcessCheckRunner::create({.executables = base() / "bin",
                                           .check_dir = check_dir(),
                                           .users = &directory_,
                                           .host_lock = lock_file().string()},
                                          &reason_)
            .status()
            .code();
    }
    [[nodiscard]] const std::string& reason() const { return reason_; }

    static constexpr fs::perms ROOT_ONLY =
        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
        fs::perms::others_read | fs::perms::others_exec;

private:
    Directory directory_{
        confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID}};
    std::string reason_;
};

TEST_F(CheckRunLockDir, RootsAloneIsAccepted) {
    EXPECT_EQ(created(), StatusCode::OK);
}

TEST_F(CheckRunLockDir, GroupWriteAloneIsRefused) {
    fs::permissions(dir(), ROOT_ONLY | fs::perms::group_write);
    EXPECT_EQ(created(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason(), dir().string() +
                            " belongs to uid 0 with mode 0775; it must be "
                            "root's, with no group or other write");
}

TEST_F(CheckRunLockDir, OtherWriteAloneIsRefused) {
    fs::permissions(dir(), ROOT_ONLY | fs::perms::others_write);
    EXPECT_EQ(created(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason(), dir().string() +
                            " belongs to uid 0 with mode 0757; it must be "
                            "root's, with no group or other write");
}

TEST_F(CheckRunLockDir, AnotherOwnerIsRefused) {
    ASSERT_EQ(::chown(dir().c_str(), NOBODY_UID, 0), 0);
    EXPECT_EQ(created(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason(), dir().string() +
                            " belongs to uid 65534 with mode 0755; it must be "
                            "root's, with no group or other write");
}

// A link to a directory that would pass is not followed.
TEST_F(CheckRunLockDir, ALinkIsRefused) {
    const fs::path real = base() / "real-run";
    fs::rename(dir(), real);
    fs::create_directory_symlink(real, dir());
    EXPECT_EQ(created(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(reason(),
              dir().string() + " is not a directory (a link is not followed)");
}

TEST_F(CheckRunRoot, ARefusedCheckUserRunsNoChecker) {
    for (const std::optional<confchild::ChildUser> user :
         {std::optional<confchild::ChildUser>{},
          std::optional<confchild::ChildUser>{
              confchild::ChildUser{.uid = 0, .gid = NOBODY_GID}},
          std::optional<confchild::ChildUser>{
              confchild::ChildUser{.uid = NOBODY_UID, .gid = 0}},
          std::optional<confchild::ChildUser>{
              confchild::ChildUser{.uid = NOBODY_UID, .gid = SCADA_GID}}}) {
        const Report report = checked(user);
        ASSERT_EQ(report.errors.size(), 1U);
        EXPECT_EQ(report.errors.front().code, CF_CHECK_FAILED);
        EXPECT_NE(report.errors.front().message.find("the user scada-check"),
                  std::string::npos)
            << report.errors.front().message;
        // No file was written for a checker, so none ran.
        EXPECT_FALSE(fs::exists(check_dir()));
    }
}

}  // namespace
}  // namespace scada::conf
