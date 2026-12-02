// `scadactl config stage` (configuration schemas 13.2, 0.15; decision
// D-207): the operator's tree copied into `staging/` whole, with its modes,
// refused whole for any entry stage 1 refuses, and never lost to a power
// cut.

#include "commit_fixture.h"
#include "confctl_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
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
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
using test_support::tree_at;
using test_support::tree_b;
namespace fs = std::filesystem;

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

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

mode_t mode_of(const fs::path& path) {
    struct stat info {};
    EXPECT_EQ(::lstat(path.c_str(), &info), 0) << path;
    return info.st_mode & 07777;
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
    const std::vector<std::pair<std::string, std::function<void()>>> cases = {
        {"a symbolic link",
         [&] { fs::create_symlink(outside, source() / "tags" / "a.yaml"); }},
        {"a hard link",
         [&] { fs::create_hard_link(outside, source() / "tags" / "a.yaml"); }},
        {"a FIFO",
         [&] {
             ASSERT_EQ(::mkfifo((source() / "tags" / "a.yaml").c_str(), 0600),
                       0);
         }},
        {"a file outside the tree's paths",
         [&] { std::ofstream(source() / "notes.txt") << "x"; }},
    };
    for (const auto& [name, change] : cases) {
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
}

TEST_F(Stage, ATreeOverItsLimitCopiesNothing) {
    context().scan_limits.max_tree_bytes = 10;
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
    ASSERT_GT(steps, 10U);
    bool saw_old = false;
    bool saw_new = false;
    for (std::size_t crash = 0; crash < steps; ++crash) {
        SCOPED_TRACE(crash);
        write_source(tree_a());
        ASSERT_EQ(stage_command(), EXIT_OK) << err();
        write_source(tree_b());
        confcommit::test_support::CrashingOps ops(crash);
        static_cast<void>(stage_with(ops));
        const auto staged = tree_at(staging());
        ASSERT_TRUE(staged == tree_a() || staged == tree_b());
        saw_old = saw_old || staged == tree_a();
        saw_new = saw_new || staged == tree_b();
        // The next command finishes it.
        write_source(staged == tree_a() ? tree_a() : tree_b());
        ASSERT_EQ(stage_command(), EXIT_OK) << err();
        EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
    }
    EXPECT_TRUE(saw_old);
    EXPECT_TRUE(saw_new);
}

}  // namespace
}  // namespace scada::confctl
