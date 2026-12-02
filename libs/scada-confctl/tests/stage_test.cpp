// `scadactl config stage` (configuration schemas 13.2, 0.15; decision
// D-207): the operator's tree copied into `staging/` whole, with its modes,
// refused whole for any entry stage 1 refuses, and never lost to a power
// cut.

#include "commit_fixture.h"
#include "confctl_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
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

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
using test_support::tree_at;
using test_support::tree_b;
namespace fs = std::filesystem;

constexpr mode_t PRIVATE_MODE = 0600;

class Stage : public ConfctlFixture {
protected:
    // `scadactl config stage <source>`: its exit code; the output in `out_`.
    int stage_command(bool json = false) {
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                        .source = source().string(),
                                        .json = json},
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
              "{\"command\":\"stage\",\"accepted\":true,\"error_count\":0,"
              "\"warning_count\":0,\"errors\":[],\"warnings\":[]}\n");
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
