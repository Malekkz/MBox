// `scadactl config stage` (configuration schemas 13.2, 0.15; decision
// D-208): the operator's tree copied into `staging/` whole, with its modes,
// refused whole for any entry stage 1 refuses, and never lost to a power
// cut.

#include "commit_fixture.h"
#include "confctl_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/flows.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
using test_support::tree_at;
using test_support::tree_b;
namespace fs = std::filesystem;

// The system's file operations, but the exchange fails with `error`, as on a
// kernel or file system without RENAME_EXCHANGE.
class NoExchangeOps final : public confcommit::FileOps {
public:
    explicit NoExchangeOps(int error) : error_(error) {}

    int make_directory(int dir, const std::string& name,
                       mode_t mode) noexcept override {
        return system().make_directory(dir, name, mode);
    }
    int open_directory(int dir, const std::string& name,
                       Fd& out) noexcept override {
        return system().open_directory(dir, name, out);
    }
    int create_file(int dir, const std::string& name, mode_t mode,
                    Fd& out) noexcept override {
        return system().create_file(dir, name, mode, out);
    }
    int open_append(int dir, const std::string& name, bool create, mode_t mode,
                    Fd& out) noexcept override {
        return system().open_append(dir, name, create, mode, out);
    }
    int write_all(int file, std::span<const char> bytes) noexcept override {
        return system().write_all(file, bytes);
    }
    int sync(int file) noexcept override { return system().sync(file); }
    int truncate(int file, off_t size) noexcept override {
        return system().truncate(file, size);
    }
    int set_owner(int file, uid_t uid, gid_t gid) noexcept override {
        return system().set_owner(file, uid, gid);
    }
    int set_mode(int file, mode_t mode) noexcept override {
        return system().set_mode(file, mode);
    }
    int rename(int dir, const std::string& from,
               const std::string& target) noexcept override {
        return system().rename(dir, from, target);
    }
    int exchange(int /*dir*/, const std::string& /*first*/,
                 const std::string& /*second*/) noexcept override {
        return error_;
    }
    int make_link(const std::string& target, int dir,
                  const std::string& name) noexcept override {
        return system().make_link(target, dir, name);
    }
    int remove(int dir, const std::string& name,
               bool directory) noexcept override {
        return system().remove(dir, name, directory);
    }

private:
    static confcommit::FileOps& system() noexcept {
        return confcommit::system_file_ops();
    }

    int error_;
};

constexpr mode_t PRIVATE_MODE = 0600;

class Stage : public ConfctlFixture {
protected:
    // `scadactl config stage <source>`: its exit code; the output in `out_`.
    int stage_command(bool json = false) {
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                        .source = source().string(),
                                        .json = json,
                                        .confirm = false,
                                        .comment = {},
                                        .version = {},
                                        .limit = {},
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
                          context(), out_, err_);
    }

    // stage_tree with the store lock, through `ops`.
    Result<StageOutcome> stage_with(confcommit::FileOps& ops) {
        Result<confstore::Store> store = confstore::Store::open(this->store());
        EXPECT_TRUE(store.ok());
        Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        EXPECT_TRUE(lock.ok());
        constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd tree(::open(source().c_str(), FLAGS));
        Context own = context();
        own.ops = &ops;
        return stage_tree(own, store.value(), lock.value(), tree.get());
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // Tree A staged, then tree B with an exchange that fails with `error`:
    // refused with `code`, tree A kept, no `staging.tmp` left.
    void expect_exchange_refused(int error, StatusCode code) {
        SCOPED_TRACE(error);
        write_source(tree_a());
        ASSERT_EQ(stage_command(), EXIT_OK) << err();
        write_source(tree_b());
        NoExchangeOps ops(error);
        const Result<StageOutcome> staged = stage_with(ops);
        ASSERT_FALSE(staged.ok());
        EXPECT_EQ(staged.status().code(), code);
        EXPECT_EQ(tree_at(staging()), tree_a());
        if (code == StatusCode::UNSUPPORTED) {
            EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
        }
    }

    // Tree B with `change`, staged: refused with CF-101, tree A kept.
    void expect_refused_whole(std::string_view name,
                              const std::function<void()>& change,
                              const fs::path& outside) {
        SCOPED_TRACE(name);
        write_source(tree_b());
        std::ofstream(outside) << "secret";
        fs::create_directories(source() / "tags");
        change();
        EXPECT_EQ(stage_command(), EXIT_FAILED);
        EXPECT_NE(out().find("error CF-101"), std::string::npos) << out();
        EXPECT_NE(out().find("not staged: 1 errors; staging/ is unchanged"),
                  std::string::npos)
            << out();
        EXPECT_EQ(tree_at(staging()), tree_a());
        EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
        fs::remove(outside);
    }

    // Tree A staged, then a stage of tree B cut after `crash` steps: the tree
    // `staging/` holds then, A or B whole (the test fails otherwise), after
    // which the next command, a stage of that same tree, leaves no
    // `staging.tmp`.
    bool cut_leaves_new_tree(std::size_t crash) {
        write_source(tree_a());
        EXPECT_EQ(stage_command(), EXIT_OK) << err();
        write_source(tree_b());
        confcommit::test_support::CrashingOps ops(crash);
        static_cast<void>(stage_with(ops));
        const bool is_new = tree_at(staging()) == tree_b();
        EXPECT_TRUE(is_new || tree_at(staging()) == tree_a());
        write_source(is_new ? tree_b() : tree_a());
        EXPECT_EQ(stage_command(), EXIT_OK) << err();
        EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
        return is_new;
    }

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

mode_t mode_of(const fs::path& path) {
    constexpr mode_t PERMISSION_BITS = 07777;
    struct stat info {};
    EXPECT_EQ(::lstat(path.c_str(), &info), 0) << path;
    return info.st_mode & PERMISSION_BITS;
}

TEST_F(Stage, TheTreeIsStagedWithItsModes) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    EXPECT_EQ(out(), "staged 3 files (83 bytes)\n");
    EXPECT_EQ(tree_at(staging()), tree_a());
    EXPECT_EQ(mode_of(staging()), 02750U);
    EXPECT_EQ(mode_of(staging() / "drivers"), 02750U);
    EXPECT_EQ(mode_of(staging() / "drivers" / "modbus"), 02750U);
    EXPECT_EQ(mode_of(staging() / "system.yaml"), 0640U);
    EXPECT_EQ(mode_of(staging() / "drivers" / "modbus" / "line1.yaml"), 0640U);
    EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
}

// A stage replaces the staged tree whole: a file the new tree lacks is gone.
TEST_F(Stage, AStageReplacesTheStagedTreeWhole) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    write_source(tree_b());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    EXPECT_EQ(tree_at(staging()), tree_b());
    EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
}

// Each entry stage 1 refuses, and a hard link, refuses the whole tree before
// a byte is written: `staging/` stays as it was.
TEST_F(Stage, ARefusedEntryCopiesNothing) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    const fs::path outside = store().parent_path() / "outside.yaml";
    const fs::path entry = source() / "tags" / "a.yaml";
    expect_refused_whole(
        "a symbolic link", [&] { fs::create_symlink(outside, entry); },
        outside);
    expect_refused_whole(
        "a hard link", [&] { fs::create_hard_link(outside, entry); }, outside);
    expect_refused_whole(
        "a FIFO", [&] { ::mkfifo(entry.c_str(), PRIVATE_MODE); }, outside);
    expect_refused_whole(
        "a file outside the tree's paths",
        [&] { std::ofstream(source() / "notes.txt") << "x"; }, outside);
}

TEST_F(Stage, ATreeOverItsLimitCopiesNothing) {
    // Tree A's first file alone is longer.
    constexpr std::size_t SMALL_TREE_BYTES = 10;
    context().scan_limits.max_tree_bytes = SMALL_TREE_BYTES;
    write_source(tree_a());
    EXPECT_EQ(stage_command(), EXIT_FAILED);
    EXPECT_NE(out().find("error CF-113"), std::string::npos) << out();
    EXPECT_FALSE(fs::exists(staging()));
}

// A link in place of the operator's tree is not followed.
TEST_F(Stage, TheTreeItselfIsNotALink) {
    write_source(tree_a());
    const fs::path real = source().parent_path() / "real";
    fs::rename(source(), real);
    fs::create_directory_symlink(real, source());
    EXPECT_EQ(stage_command(), EXIT_FAILED);
    EXPECT_NE(err().find("cannot be opened as a directory"), std::string::npos)
        << err();
    EXPECT_FALSE(fs::exists(staging()));
}

// A `staging.tmp` an earlier stage left is removed before anything else.
TEST_F(Stage, ALeftStagingTmpIsRemoved) {
    fs::create_directories(store() / "staging.tmp" / "tags");
    std::ofstream(store() / "staging.tmp" / "tags" / "old.yaml") << "x";
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
    EXPECT_EQ(tree_at(staging()), tree_a());
}

TEST_F(Stage, JsonSaysWhatWasStaged) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(true), EXIT_OK) << err();
    EXPECT_EQ(out(),
              "{\"command\":\"stage\",\"outcome\":\"accepted\","
              "\"accepted\":true,\"error_count\":0,\"warning_count\":0,"
              "\"errors\":[],\"warnings\":[]}\n");
}

// A write that fails (a full disk among others) refuses the stage, and
// `staging/` stays as it was.
TEST_F(Stage, AFailedWriteChangesNothing) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    write_source(tree_b());
    confcommit::test_support::CrashingOps ops;
    ops.fail_once("write");
    const Result<StageOutcome> staged = stage_with(ops);
    ASSERT_FALSE(staged.ok());
    EXPECT_EQ(tree_at(staging()), tree_a());
}

// Where the exchange is not supported (EINVAL, ENOSYS, EOPNOTSUPP), the stage
// is refused as UNSUPPORTED and changes nothing: the new tree is removed,
// the old one kept (13.2, 0.15).
TEST_F(Stage, NoExchangeChangesNothing) {
    for (const int error : {EINVAL, ENOSYS, EOPNOTSUPP}) {
        expect_exchange_refused(error, StatusCode::UNSUPPORTED);
    }
    // Any other error is not called unsupported.
    expect_exchange_refused(EBUSY, StatusCode::IO_ERROR);
}

// The place of each call a stage makes.
class Steps {
public:
    explicit Steps(const std::vector<std::string>& calls) : calls_(&calls) {}

    [[nodiscard]] std::ptrdiff_t of(std::string_view call) const {
        return confcommit::test_support::place_of(*calls_, std::string(call));
    }
    [[nodiscard]] std::string after(std::ptrdiff_t place,
                                    std::ptrdiff_t steps) const {
        return calls_->at(static_cast<std::size_t>(place + steps));
    }

    // `file` made, given its owner and mode, written and synced, in that
    // order and nothing between.
    void expect_file_written(std::string_view file) const {
        SCOPED_TRACE(file);
        const std::ptrdiff_t made = of("create " + std::string(file));
        ASSERT_GE(made, 0);
        EXPECT_EQ(after(made, 1), "set_owner");
        EXPECT_EQ(after(made, 2), "set_mode");
        EXPECT_EQ(after(made, 3), "write");
        EXPECT_EQ(after(made, 4), "sync " + std::string(file));
    }

    // Each directory synced after what it holds, deepest first.
    void expect_directories_after_contents() const {
        EXPECT_LT(of("sync line1.yaml"), of("sync modbus"));
        EXPECT_LT(of("sync modbus"), of("sync drivers"));
        EXPECT_LT(of("sync drivers"), of("sync staging.tmp"));
    }

    // The exchange after the tree is synced, the store's root `root` synced
    // at once after it, and only then the old tree removed.
    void expect_exchange_then_sync(const std::string& root) const {
        const std::ptrdiff_t exchanged = of("exchange staging.tmp staging");
        EXPECT_LT(of("sync staging.tmp"), exchanged);
        EXPECT_EQ(after(exchanged, 1), "sync " + root);
        EXPECT_GT(of("remove staging.tmp"), exchanged + 1);
    }

private:
    const std::vector<std::string>* calls_;
};

// The steps of a stage come in 13.2's order: each file given its group and
// mode before a byte is written, written and synced; each directory synced
// after what it holds; then the exchange, the store's root synced, and only
// then the old tree removed.
TEST_F(Stage, StepsComeInTheOrderOf13_2) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    write_source(tree_a());
    confcommit::test_support::CrashingOps ops;
    ASSERT_TRUE(stage_with(ops).ok());
    const Steps steps(ops.calls());
    for (const std::string_view file :
         {"system.yaml", "areas.yaml", "line1.yaml"}) {
        steps.expect_file_written(file);
    }
    steps.expect_directories_after_contents();
    steps.expect_exchange_then_sync(store().filename().string());
}

// A power cut after any step of a stage leaves the old or the new
// `staging/`, whole, never none; the next command's recovery removes what
// it left in `staging.tmp`.
TEST_F(Stage, APowerCutLeavesTheOldOrTheNewTree) {
    write_source(tree_a());
    ASSERT_EQ(stage_command(), EXIT_OK) << err();
    write_source(tree_b());
    confcommit::test_support::CrashingOps count;
    ASSERT_TRUE(stage_with(count).ok());
    const std::size_t steps = count.steps();
    // A file of three, two directories, the exchange: far more than this.
    constexpr std::size_t FEWEST_STEPS = 10;
    ASSERT_GT(steps, FEWEST_STEPS);
    std::size_t new_trees = 0;
    for (std::size_t crash = 0; crash < steps; ++crash) {
        SCOPED_TRACE(crash);
        if (cut_leaves_new_tree(crash)) {
            ++new_trees;
        }
    }
    EXPECT_GT(new_trees, 0U);
    EXPECT_LT(new_trees, steps);
}

}  // namespace
}  // namespace scada::confctl
