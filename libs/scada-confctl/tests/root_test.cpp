// The config commands as root (sudo ctest --preset root; decision D-208):
// the built scadactl, run as uid 65534, plain and as a set-user-id copy,
// refuses every config command before it opens the tree it is given (C-1);
// `stage` gives what it writes the staging group, not root's own; and
// `validate` refuses a private directory's parent that is not root's.

#include "confctl_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/flows.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <fcntl.h>
#include <grp.h>
#include <gtest/gtest.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
using test_support::tree_at;
namespace fs = std::filesystem;

constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;
// The exit of a child that could not become nobody or run the program.
constexpr int COULD_NOT_RUN = 127;
constexpr std::size_t READ_BYTES = 4096;

fs::path scadactl() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADACTL_EXECUTABLE");
    return path == nullptr ? fs::path() : fs::path(path);
}

// What a run of a program as nobody gave.
struct NobodyRun {
    int exit_status = -1;
    std::string errors;
};

// Runs `program` with `arguments` as uid and gid 65534, with no
// supplementary groups; its standard error is kept.
NobodyRun run_as_nobody(const fs::path& program,
                        const std::vector<std::string>& arguments) {
    NobodyRun run;
    std::array<int, 2> pipe_ends{-1, -1};
    if (::pipe2(pipe_ends.data(), O_CLOEXEC) != 0) {
        ADD_FAILURE() << "no pipe";
        return run;
    }
    // Everything the child needs, made before the fork.
    const std::string path = program.string();
    std::vector<std::string> owned = {path};
    owned.insert(owned.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& argument : owned) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        static_cast<void>(::dup2(pipe_ends[1], STDERR_FILENO));
        if (::setgroups(0, nullptr) != 0 || ::setgid(NOBODY_GID) != 0 ||
            ::setuid(NOBODY_UID) != 0) {
            ::_exit(COULD_NOT_RUN);
        }
        ::execv(path.c_str(), argv.data());
        ::_exit(COULD_NOT_RUN);
    }
    static_cast<void>(::close(pipe_ends[1]));
    std::array<char, READ_BYTES> buffer{};
    while (true) {
        const ssize_t got = ::read(pipe_ends[0], buffer.data(), buffer.size());
        if (got <= 0) {
            break;
        }
        run.errors.append(buffer.data(), static_cast<std::size_t>(got));
    }
    static_cast<void>(::close(pipe_ends[0]));
    int status = 0;
    if (child > 0 && ::waitpid(child, &status, 0) == child &&
        WIFEXITED(status)) {
        run.exit_status = WEXITSTATUS(status);
    }
    return run;
}

class Root : public ConfctlFixture {
protected:
    void SetUp() override {
        ConfctlFixture::SetUp();
        ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
        // nobody reaches the copies and the tree, as anyone could.
        const fs::path base = store().parent_path();
        fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                                  fs::perms::group_exec |
                                  fs::perms::others_read |
                                  fs::perms::others_exec);
        fs::permissions(source(), fs::perms::owner_all | fs::perms::group_read |
                                      fs::perms::group_exec |
                                      fs::perms::others_read |
                                      fs::perms::others_exec);
        fs::create_directories(base / "bin");
        plain_ = base / "bin" / "scadactl";
        setuid_ = base / "bin" / "scadactl-setuid";
        fs::copy_file(scadactl(), plain_);
        fs::copy_file(scadactl(), setuid_);
        ASSERT_EQ(::chmod(setuid_.c_str(), 04755), 0);
    }

    [[nodiscard]] const fs::path& plain() const { return plain_; }
    [[nodiscard]] const fs::path& set_user_id() const { return setuid_; }

private:
    fs::path plain_;
    fs::path setuid_;
};

// `program` run as nobody with `command`: exit 2 with C-1's message.
void expect_refused_as_nobody(const fs::path& program,
                              const std::vector<std::string>& command) {
    SCOPED_TRACE(program.filename().string() + " " + command.at(1));
    const NobodyRun run = run_as_nobody(program, command);
    EXPECT_EQ(run.exit_status, EXIT_REFUSED) << run.errors;
    EXPECT_NE(run.errors.find("scadactl config must run as root, "
                              "not set-user-id"),
              std::string::npos)
        << run.errors;
}

// Root's, with group `group`.
void expect_owned(const fs::path& path, gid_t group) {
    struct stat info {};
    ASSERT_EQ(::lstat(path.c_str(), &info), 0) << path;
    EXPECT_EQ(info.st_uid, 0U) << path;
    EXPECT_EQ(info.st_gid, group) << path;
}

// Root's, with group `group`, and the mode of `staging/`'s entries (13.2):
// 2750 for a directory, 0640 for a file.
void expect_staged(const fs::path& path, gid_t group) {
    constexpr mode_t DIRECTORY_MODE = 02750;
    constexpr mode_t FILE_MODE = 0640;
    constexpr mode_t PERMISSION_BITS = 07777;
    expect_owned(path, group);
    struct stat info {};
    ASSERT_EQ(::lstat(path.c_str(), &info), 0) << path;
    EXPECT_EQ(info.st_mode & PERMISSION_BITS,
              S_ISDIR(info.st_mode) ? DIRECTORY_MODE : FILE_MODE)
        << path;
}

// The built scadactl as nobody, plain and set-user-id root: each config
// command exits 2 with C-1's message, and the tree it names is never
// opened (inotify sees no open of it, nor of anything in it).
TEST_F(Root, ScadactlAsNobodyOpensNothing) {
    write_source(tree_a());
    const int watcher = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    ASSERT_GE(watcher, 0);
    ASSERT_GE(
        ::inotify_add_watch(watcher, source().c_str(), IN_OPEN | IN_ACCESS), 0);
    for (const fs::path& program : {plain(), set_user_id()}) {
        expect_refused_as_nobody(program,
                                 {"config", "stage", source().string()});
        expect_refused_as_nobody(program, {"config", "validate"});
        expect_refused_as_nobody(
            program, {"config", "commit", "--confirm", "--comment", "ana"});
        expect_refused_as_nobody(program,
                                 {"config", "rollback", "1", "--confirm"});
        expect_refused_as_nobody(program, {"config", "history"});
        expect_refused_as_nobody(program, {"config", "diff"});
        expect_refused_as_nobody(program, {"config", "diff", "1", "2"});
    }
    std::array<char, READ_BYTES> events{};
    EXPECT_LT(::read(watcher, events.data(), events.size()), 0)
        << "the tree was opened";
    EXPECT_EQ(errno, EAGAIN);
    static_cast<void>(::close(watcher));
}

// As root, what `stage` writes gets the staging group given, not root's own
// group (13.2: `scada-check`): fchown before a byte is written.
TEST_F(Root, TheStagedTreeHasTheStagingGroup) {
    context().owner = confcommit::StoreOwner{.uid = 0, .gid = 0};
    context().staging_group = NOBODY_GID;
    write_source(tree_a());
    std::ostringstream out;
    std::ostringstream err;
    ASSERT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                       .source = source().string(),
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_OK)
        << err.str();
    ASSERT_EQ(tree_at(staging()), tree_a());
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(staging())) {
        expect_owned(entry.path(), NOBODY_GID);
    }
    expect_owned(staging(), NOBODY_GID);
}

// Writes `rechecked.tmp/` from the operator's tree as `--observe` does
// (13.2, 0.16): under the store lock, with the copy's own writer.
void write_rechecked_of(const Context& context, const fs::path& store_path,
                        const fs::path& tree_path) {
    const Result<confstore::Store> store = confstore::Store::open(store_path);
    ASSERT_TRUE(store.ok()) << store.status().message();
    const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store.value(), "test", std::chrono::milliseconds(0));
    ASSERT_TRUE(lock.ok());
    const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open(2)
    const Fd tree(::open(tree_path.c_str(), flags));
    ASSERT_TRUE(tree.valid());
    const Result<StageOutcome> written =
        write_rechecked(context, store.value(), lock.value(), tree.get());
    ASSERT_TRUE(written.ok()) << written.status().message();
    EXPECT_TRUE(written.value().staged);
}

// The PR 270 review: the copy an automatic commit validates has the owner,
// group and modes of `staging/` (13.2, 0.16): root, the staging group,
// directories 2750 and files 0640, whatever the umask.
TEST_F(Root, TheRecheckedCopyHasTheStagingOwnerAndModes) {
    context().owner = confcommit::StoreOwner{.uid = 0, .gid = 0};
    context().staging_group = NOBODY_GID;
    write_source(tree_a());
    write_rechecked_of(context(), store(), source());
    const fs::path copy = store() / confstore::RECHECKED_TMP;
    ASSERT_EQ(tree_at(copy), tree_a());
    expect_staged(copy, NOBODY_GID);
    std::size_t files = 0;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(copy)) {
        expect_staged(entry.path(), NOBODY_GID);
        files += entry.is_directory() ? 0U : 1U;
    }
    EXPECT_GT(files, 0U);
}

// The private directory's parent must be the caller's (the review of PR
// 255): a sticky parent anyone may write, as /var/tmp is, but owned by
// 65534, is refused before anything is made in it; owned by root, it is
// not.
TEST_F(Root, APrivateDirectorysParentOwnedByAnotherIsRefused) {
    write_source(tree_a());
    std::ostringstream staged;
    std::ostringstream staged_err;
    ASSERT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                       .source = source().string(),
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), staged, staged_err),
              EXIT_OK)
        << staged_err.str();
    const fs::path parent = store().parent_path() / "shared-tmp";
    fs::create_directory(parent);
    ASSERT_EQ(::chmod(parent.c_str(), 01777), 0);
    ASSERT_EQ(::chown(parent.c_str(), NOBODY_UID, NOBODY_GID), 0);
    context().temporary_parent = parent;
    const std::string refusal =
        "the parent of a private directory must be the caller's";
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find(refusal), std::string::npos) << err.str();
    EXPECT_TRUE(fs::is_empty(parent));
    // Root's, the same parent passes the check (the child then fails, as
    // the fixture installs none).
    ASSERT_EQ(::chown(parent.c_str(), 0, 0), 0);
    out.str({});
    err.str({});
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_EQ(err.str().find(refusal), std::string::npos) << err.str();
    EXPECT_TRUE(fs::is_empty(parent));
}

}  // namespace
}  // namespace scada::confctl
