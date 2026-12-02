// Recovery that reconciles from the history, the recovery a commit runs
// first, the lock's store, the switch's durability, the tree's depth,
// retention's protected versions, and the order of each fsync
// (configuration schemas 13.2, 13.4, 13.5; decision D-196).

#include "commit_fixture.h"

#include "scada/common/fd.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/types.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::confcommit {
namespace {

using confstore::ApplyState;
using test_support::between;
using test_support::COMMIT_MS;
using test_support::CrashingOps;
using test_support::HASH_A;
using test_support::HASH_B;
using test_support::place_of;
using test_support::results_of;
using test_support::sample_request;
using test_support::StoreFixture;
namespace fs = std::filesystem;

constexpr std::int64_t NOW_MS = COMMIT_MS + 60'000;
constexpr std::size_t KEEP_ONE = 1;
constexpr std::uint64_t REPORTED_MS = 250;

class ReconcileTest : public StoreFixture {
protected:
    Result<RecoveryReport> run(FileOps& ops = system_file_ops()) {
        return recover(store(), lock(), NOW_MS, owner(), true, ops);
    }

    [[nodiscard]] VersionNumber active_version() const {
        const Result<VersionNumber> active = store().active_number();
        EXPECT_TRUE(active.ok());
        return active.ok() ? active.value() : 0;
    }

    [[nodiscard]] std::string sync_root() const {
        return "sync " + root().filename().string();
    }

    // Records `version`'s apply as `failed` without a switch back.
    void mark_failed(VersionNumber version) {
        confstore::ApplyRecord record = apply();
        record.state = ApplyState::FAILED;
        record.finished_ms = COMMIT_MS + 1;
        ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
        confstore::ResultEntry result;
        result.version = version;
        result.time_ms = COMMIT_MS + 1;
        result.result = ApplyState::FAILED;
        ASSERT_TRUE(append_history(store(), lock(), result, owner()).ok());
    }

    // Version 1 applied, version 2 committed, then `apply.json` turned
    // `reverting` to version `revert_to` with `active` still on 2.
    void reverting_to(VersionNumber revert_to) {
        commit_ok(sample_request());
        mark_applied(1);
        commit_ok(sample_request(HASH_B));
        confstore::ApplyRecord record = apply();
        record.state = ApplyState::REVERTING;
        record.revert_to = revert_to;
        ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    }
};

// The one result of `version`, and the test fails unless there is exactly
// one.
confstore::ResultEntry only_result(
    const std::vector<confstore::HistoryEntry>& entries,
    VersionNumber version) {
    const std::vector<confstore::ResultEntry> found =
        results_of(entries, version);
    EXPECT_EQ(found.size(), 1U) << "results of version " << version;
    return found.empty() ? confstore::ResultEntry{} : found.front();
}

TEST_F(ReconcileTest, AStartedEntryWhoseSyncFailedIsClosed) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ops.fail_once("sync history");
    EXPECT_FALSE(
        commit(store(), lock(), sample_request(HASH_B), owner(), ops).ok());
    // The line reached the file; only its sync failed.
    ASSERT_EQ(history().size(), 3U);
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().not_applied, std::vector<VersionNumber>{2});
    EXPECT_EQ(only_result(history(), 2).result, ApplyState::NOT_APPLIED);
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    EXPECT_EQ(active_version(), 1U);
}

TEST_F(ReconcileTest, AFailedApplyWriteIsClosedByTheNextCommit) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ops.fail_once("create apply.json.tmp");
    EXPECT_FALSE(
        commit(store(), lock(), sample_request(HASH_B), owner(), ops).ok());
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
    // The next commit recovers first, as a command, not after a boot.
    EXPECT_EQ(commit_ok(sample_request(HASH_B)), 3U);
    const confstore::ResultEntry result = only_result(history(), 2);
    EXPECT_EQ(result.result, ApplyState::NOT_APPLIED);
    EXPECT_FALSE(result.after_restart);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "3"}));
}

TEST_F(ReconcileTest, ACommitFinishesAStartedApplyThatActiveDoesNotName) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    EXPECT_EQ(commit_ok(sample_request(HASH_B)), 3U);
    EXPECT_EQ(only_result(history(), 2).result, ApplyState::NOT_APPLIED);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "3"}));
}

TEST_F(ReconcileTest, ADamagedHistoryStillLetsASwitchBackFinish) {
    reverting_to(1);
    const std::string good = test_support::file_text(root() / "history");
    std::ofstream(root() / "history", std::ios::app) << "{}\n{}\n";
    EXPECT_EQ(run().status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(active_version(), 1U);
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, ApplyState::FAILED);
    EXPECT_TRUE(record.after_restart);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
    // Once the history is repaired, its result comes from the record.
    std::ofstream(root() / "history", std::ios::trunc | std::ios::binary)
        << good;
    ASSERT_TRUE(run().ok());
    const confstore::ResultEntry result = only_result(history(), 2);
    EXPECT_EQ(result.result, ApplyState::FAILED);
    EXPECT_EQ(result.switched_back_to, std::optional<VersionNumber>(1));
    EXPECT_EQ(result.last_good, std::optional<VersionNumber>(1));
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(ReconcileTest, ASwitchBackToAMissingVersionStops) {
    reverting_to(1);
    fs::remove_all(versions() / "1");
    EXPECT_EQ(run().status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(active_version(), 2U);
    EXPECT_EQ(apply().state, ApplyState::REVERTING);
    EXPECT_TRUE(results_of(history(), 2).empty());
}

TEST_F(ReconcileTest, AnAppliedResultIsItsOwnLastGood) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    // The observer's record written, its history result lost.
    confstore::ApplyRecord record = apply();
    record.state = ApplyState::APPLIED;
    record.finished_ms = COMMIT_MS + 1;
    ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    // Reported as a result taken from the record, never as `not applied`.
    EXPECT_EQ(report.value().results_from_apply, std::vector<VersionNumber>{2});
    EXPECT_TRUE(report.value().not_applied.empty());
    const confstore::ResultEntry result = only_result(history(), 2);
    EXPECT_EQ(result.result, ApplyState::APPLIED);
    EXPECT_EQ(result.last_good, std::optional<VersionNumber>(2));
}

TEST_F(ReconcileTest, AFinalApplyWithoutItsResultIsNeverTakenForNotApplied) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    // The observer's record written `applied`, its history result lost;
    // version 2 stays active.
    confstore::ApplyRecord record = apply();
    record.state = ApplyState::APPLIED;
    record.finished_ms = COMMIT_MS + 1;
    record.reports = {{"io", REPORTED_MS, 0}};
    ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    EXPECT_EQ(commit_ok(sample_request(HASH_B)), 3U);
    // The result is the record's: its state, its time, its reports.
    const confstore::ResultEntry result = only_result(history(), 2);
    EXPECT_EQ(result.result, ApplyState::APPLIED);
    EXPECT_EQ(result.time_ms, COMMIT_MS + 1);
    EXPECT_EQ(result.reports, record.reports);
    EXPECT_EQ(result.last_good, std::optional<VersionNumber>(2));
    // Version 3 never reached `active`: a later recovery closes it, and
    // version 2, the one a switch back would need, stays.
    ASSERT_TRUE(switch_active(store(), lock(), 2).ok());
    ASSERT_TRUE(run().ok());
    EXPECT_EQ(only_result(history(), 3).result, ApplyState::NOT_APPLIED);
    EXPECT_EQ(only_result(history(), 2).result, ApplyState::APPLIED);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(ReconcileTest, TheActiveVersionIsNeverClosedOrRemoved) {
    commit_ok(sample_request());
    mark_applied(1);
    const confstore::ApplyRecord applied = apply();
    commit_ok(sample_request(HASH_B));
    // `apply.json` back on version 1 while `active` names version 2.
    ASSERT_TRUE(write_apply(store(), lock(), applied, owner()).ok());
    ASSERT_TRUE(run().ok());
    EXPECT_TRUE(results_of(history(), 2).empty());
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(ReconcileTest, AnActiveVersionThatNothingReportedStays) {
    commit_ok(sample_request());
    mark_applied(1);
    fs::copy(versions() / "1", versions() / "2", fs::copy_options::recursive);
    ASSERT_TRUE(switch_active(store(), lock(), 2).ok());
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_TRUE(report.value().removed_unreported.empty());
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(ReconcileTest, ALockOfAnotherStoreIsRefused) {
    std::optional<test::TempDirectory> other_root =
        test::TempDirectory::create("scada-confcommit-other-");
    if (!other_root.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    Result<confstore::Store> other =
        confstore::Store::open(other_root.value().path().string());
    ASSERT_TRUE(other.ok());
    const Result<confstore::StoreLock> other_lock =
        confstore::StoreLock::acquire(other.value(), "other",
                                      std::chrono::milliseconds(0));
    ASSERT_TRUE(other_lock.ok());
    EXPECT_EQ(commit(store(), other_lock.value(), sample_request(), owner())
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_FALSE(fs::exists(versions()));
    EXPECT_EQ(
        recover(store(), other_lock.value(), NOW_MS, owner()).status().code(),
        StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(apply_retention(store(), other_lock.value(), KEEP_ONE, "")
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
}

TEST_F(ReconcileTest, ASwitchWhoseSyncFailsIsNotDurable) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ops.fail_next_after("rename active.tmp active");
    const Result<CommitOutcome> outcome =
        commit(store(), lock(), sample_request(HASH_B), owner(), ops);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().version, 2U);
    EXPECT_FALSE(outcome.value().durable);
    EXPECT_EQ(active_version(), 2U);
}

TEST_F(ReconcileTest, ASwitchThatFailsBeforeTheRenameIsAnError) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ops.fail_once("rename active.tmp");
    EXPECT_FALSE(
        commit(store(), lock(), sample_request(HASH_B), owner(), ops).ok());
    EXPECT_EQ(active_version(), 1U);
}

TEST_F(ReconcileTest, RetentionKeepsTheLastGoodVersion) {
    commit_ok(sample_request(HASH_A));
    mark_applied(1);
    for (VersionNumber version = 2; version <= 4; ++version) {
        EXPECT_EQ(commit_ok(sample_request(HASH_B)), version);
        mark_failed(version);
    }
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), KEEP_ONE, "");
    ASSERT_TRUE(removed.ok());
    EXPECT_EQ(removed.value(), (std::vector<VersionNumber>{2, 3}));
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "4"}));
}

TEST_F(ReconcileTest, RetentionKeepsThePreviousOfAnUnfinishedApply) {
    commit_ok(sample_request(HASH_A));
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    mark_failed(2);
    commit_ok(sample_request(HASH_B));  // started, previous 2
    ASSERT_EQ(apply().previous, std::optional<VersionNumber>(2));
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), KEEP_ONE, "");
    ASSERT_TRUE(removed.ok());
    EXPECT_TRUE(removed.value().empty());
}

TEST_F(ReconcileTest, RetentionKeepsTheVersionOfAnUnfinishedApply) {
    commit_ok(sample_request(HASH_A));
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    // Cut before `active` moved, and no recovery yet: `started` for 2.
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), 0, "");
    ASSERT_TRUE(removed.ok());
    EXPECT_TRUE(removed.value().empty());
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(ReconcileTest, ATreeDeeperThanItsBoundIsRefused) {
    CommitRequest request = sample_request();
    request.tree.push_back({"drivers/modbus/more/line2.yaml", "x\n"});
    EXPECT_EQ(commit(store(), lock(), request, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    commit_ok(sample_request());
    const fs::path deep = versions() / "1" / "tree" / "drivers" / "modbus";
    fs::create_directory(deep / "more");
    std::ofstream(deep / "more" / "line2.yaml") << "x\n";
    EXPECT_EQ(read_tree(store(), 1).status().code(), StatusCode::DATA_CORRUPT);
}

// Removal is bounded by its entries, not their depth (the review of PR 257):
// a `.del` or `.tmp` any writer left is always removed, holding two
// descriptors at a time, and a link in it is removed, never followed.
TEST_F(ReconcileTest, RemovalTakesAnyDepth) {
    commit_ok(sample_request());
    mark_applied(1);
    constexpr int LEVELS = 200;
    fs::path deeper = versions() / "3.del";
    for (int level = 0; level < LEVELS; ++level) {
        deeper /= "d";
    }
    fs::create_directories(deeper);
    std::ofstream(deeper / "file.yaml") << "x\n";
    fs::create_symlink(root() / "history", deeper / "elsewhere");
    fs::create_directories(versions() / "4.tmp" / "tree" / "a" / "b" / "c");
    {
        const test_support::LowFileLimit limit;
        ASSERT_TRUE(run().ok());
    }
    EXPECT_FALSE(fs::exists(versions() / "3.del"));
    EXPECT_FALSE(fs::exists(versions() / "4.tmp"));
    EXPECT_TRUE(fs::exists(root() / "history"));
}

// File operations that, once, rename a directory out of the tree being
// removed just as a file in it is removed: the concurrent rename of the
// review of PR 257, S4.
class RenamingOps final : public FileOps {
public:
    RenamingOps(fs::path from, fs::path target)
        : from_(std::move(from)), to_(std::move(target)) {}
    int make_directory(int dir, const std::string& name,
                       mode_t mode) noexcept override {
        return system_file_ops().make_directory(dir, name, mode);
    }
    int open_directory(int dir, const std::string& name,
                       Fd& out) noexcept override {
        return system_file_ops().open_directory(dir, name, out);
    }
    int create_file(int dir, const std::string& name, mode_t mode,
                    Fd& out) noexcept override {
        return system_file_ops().create_file(dir, name, mode, out);
    }
    int open_append(int dir, const std::string& name, bool create, mode_t mode,
                    Fd& out) noexcept override {
        return system_file_ops().open_append(dir, name, create, mode, out);
    }
    int write_all(int file, std::span<const char> bytes) noexcept override {
        return system_file_ops().write_all(file, bytes);
    }
    int sync(int file) noexcept override {
        return system_file_ops().sync(file);
    }
    int truncate(int file, off_t size) noexcept override {
        return system_file_ops().truncate(file, size);
    }
    int set_owner(int file, uid_t uid, gid_t gid) noexcept override {
        return system_file_ops().set_owner(file, uid, gid);
    }
    int set_mode(int file, mode_t mode) noexcept override {
        return system_file_ops().set_mode(file, mode);
    }
    int rename(int dir, const std::string& from,
               const std::string& target) noexcept override {
        return system_file_ops().rename(dir, from, target);
    }
    int exchange(int dir, const std::string& first,
                 const std::string& second) noexcept override {
        return system_file_ops().exchange(dir, first, second);
    }
    int make_link(const std::string& target, int dir,
                  const std::string& name) noexcept override {
        return system_file_ops().make_link(target, dir, name);
    }
    int remove(int dir, const std::string& name,
               bool directory) noexcept override {
        if (!renamed_ && name == "file.yaml") {
            renamed_ = true;
            std::error_code error;
            fs::rename(from_, to_, error);
        }
        return system_file_ops().remove(dir, name, directory);
    }

private:
    fs::path from_;
    fs::path to_;
    bool renamed_ = false;
};

// A directory renamed out of the tree while it is removed: going up through
// `..` would reach the store's root; the removal stops instead, and nothing
// outside the tree is removed (the review of PR 257, S4).
TEST_F(ReconcileTest, RemovalNeverLeavesItsTree) {
    commit_ok(sample_request());
    mark_applied(1);
    const fs::path inner = versions() / "3.del" / "a" / "b";
    fs::create_directories(inner);
    std::ofstream(inner / "file.yaml") << "x\n";
    RenamingOps ops(inner, root() / "b");
    const Result<RecoveryReport> recovered =
        recover(store(), lock(), test_support::COMMIT_MS, owner(), false, ops);
    EXPECT_EQ(recovered.status().code(), StatusCode::FAILED_PRECONDITION);
    for (const char* kept :
         {"history", "apply.json", "lock", "versions", "b"}) {
        EXPECT_TRUE(fs::exists(root() / kept)) << kept;
    }
    EXPECT_TRUE(fs::exists(versions() / "1"));
}

// The place of the first removal in `calls`.
std::ptrdiff_t first_removal(const std::vector<std::string>& calls) {
    const auto found = std::ranges::find_if(calls, [](const std::string& call) {
        return call.starts_with("remove ");
    });
    return found - calls.begin();
}

TEST_F(ReconcileTest, RemovalSyncsTheRenameThenRemovesDeepestFirst) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    CrashingOps ops;
    ASSERT_TRUE(remove_version(store(), lock(), 2, ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::ptrdiff_t rename = place_of(calls, "rename 2 2.del");
    const std::ptrdiff_t first_remove = first_removal(calls);
    EXPECT_TRUE(between(calls, rename, first_remove, "sync versions"));
    const std::ptrdiff_t file = place_of(calls, "remove line1.yaml");
    const std::ptrdiff_t modbus = place_of(calls, "remove modbus");
    const std::ptrdiff_t drivers = place_of(calls, "remove drivers");
    const std::ptrdiff_t tree = place_of(calls, "remove tree");
    EXPECT_LT(file, modbus);
    EXPECT_LT(modbus, drivers);
    EXPECT_LT(drivers, tree);
    EXPECT_EQ(calls.back(), "remove 2.del");
}

TEST_F(ReconcileTest, LeftoversAreRemovedThenVersionsIsSynced) {
    commit_ok(sample_request());
    mark_applied(1);
    fs::create_directory(versions() / "2.tmp");
    CrashingOps ops;
    ASSERT_TRUE(run(ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::ptrdiff_t removed = place_of(calls, "remove 2.tmp");
    EXPECT_TRUE(between(calls, removed,
                        static_cast<std::ptrdiff_t>(calls.size()),
                        "sync versions"));
}

TEST_F(ReconcileTest, TheHistoryLineAndANewHistoryFileAreSynced) {
    CrashingOps ops;
    ASSERT_TRUE(commit(store(), lock(), sample_request(), owner(), ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::ptrdiff_t line = place_of(calls, "open_append history");
    const std::ptrdiff_t synced = place_of(calls, "sync history", line);
    const std::ptrdiff_t apply_file = place_of(calls, "create apply.json.tmp");
    EXPECT_LT(synced, apply_file);
    EXPECT_TRUE(between(calls, synced, apply_file, sync_root()))
        << "a new history file's name is synced";
}

TEST_F(ReconcileTest, ARotationIsSynced) {
    confstore::ResultEntry entry;
    entry.version = 1;
    const Result<std::string> line = confstore::write_history_entry(entry);
    ASSERT_TRUE(line.ok());
    std::string full;
    while (full.size() + line.value().size() <= confstore::MAX_HISTORY_BYTES) {
        full += line.value();
    }
    std::ofstream(root() / "history", std::ios::binary) << full;
    CrashingOps ops;
    ASSERT_TRUE(append_history(store(), lock(), entry, owner(), ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::ptrdiff_t rotated = place_of(calls, "rename history history.1");
    EXPECT_EQ(calls.at(static_cast<std::size_t>(rotated) + 1), sync_root());
    EXPECT_EQ(calls.back(), sync_root());
}

TEST_F(ReconcileTest, AHistoryOfOnlyATornLineIsReplaced) {
    std::ofstream(root() / "history", std::ios::binary)
        << R"({"format":"scada-con)";
    confstore::ResultEntry entry;
    entry.version = 1;
    entry.result = ApplyState::APPLIED;
    ASSERT_TRUE(append_history(store(), lock(), entry, owner()).ok());
    const Result<std::string> line = confstore::write_history_entry(entry);
    ASSERT_TRUE(line.ok());
    EXPECT_EQ(test_support::file_text(root() / "history"), line.value());
}

}  // namespace
}  // namespace scada::confcommit
