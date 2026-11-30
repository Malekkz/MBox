// A commit, and a recovery, stopped after each of their steps, as a power
// cut or a kill stops them, and what the next start finds (configuration
// schemas 13.4, 13.5, conformance test 16; decision D-196).
//
// What this models: the process ends after any call, and the file system
// keeps every call made before it. It does not model a cache that loses
// data written but not synced; the order of the syncs that protects against
// that is checked by `CommitTest.StepsComeInTheOrderOf13_4`.

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit {
namespace {

using test_support::COMMIT_MS;
using test_support::CrashingOps;
using test_support::HASH_A;
using test_support::HASH_B;
using test_support::sample_request;
namespace fs = std::filesystem;
using std::chrono::milliseconds;

constexpr std::int64_t NOW_MS = COMMIT_MS + 60'000;

StoreOwner owner() {
    return {::geteuid(), ::getegid()};
}

// A store in a temporary directory, opened with its lock, as one process
// sees it.
class OpenStore {
public:
    OpenStore(const fs::path& root, const char* command) {
        Result<confstore::Store> store = confstore::Store::open(root.string());
        if (!store.ok()) {
            return;
        }
        store_.emplace(std::move(store).value());
        Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store_.value(), command, milliseconds(0));
        if (lock.ok()) {
            lock_.emplace(std::move(lock).value());
        }
    }

    [[nodiscard]] bool ok() const {
        return store_.has_value() && lock_.has_value();
    }
    [[nodiscard]] const confstore::Store& store() const {
        if (!store_.has_value()) {
            std::abort();
        }
        return store_.value();
    }
    [[nodiscard]] const confstore::StoreLock& lock() const {
        if (!lock_.has_value()) {
            std::abort();
        }
        return lock_.value();
    }

private:
    std::optional<confstore::Store> store_;
    std::optional<confstore::StoreLock> lock_;
};

// Version 1 committed and applied.
void prepare(const confstore::Store& store, const confstore::StoreLock& lock) {
    ASSERT_TRUE(commit(store, lock, sample_request(HASH_A), owner()).ok());
    confstore::ApplyRecord record;
    record.version = 1;
    record.state = confstore::ApplyState::APPLIED;
    record.started_ms = COMMIT_MS;
    record.finished_ms = COMMIT_MS + 1;
    ASSERT_TRUE(write_apply(store, lock, record, owner()).ok());
    confstore::ResultEntry result;
    result.version = 1;
    result.time_ms = COMMIT_MS + 1;
    result.result = confstore::ApplyState::APPLIED;
    ASSERT_TRUE(append_history(store, lock, result, owner()).ok());
}

std::vector<confstore::HistoryEntry> history_of(const confstore::Store& store) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), "history", confstore::MAX_HISTORY_BYTES);
    if (!text.ok()) {
        return {};
    }
    const Result<confstore::History> history =
        confstore::read_history(text.value());
    EXPECT_TRUE(history.ok());
    return history.ok() ? history.value().entries
                        : std::vector<confstore::HistoryEntry>{};
}

confstore::ApplyRecord apply_of(const confstore::Store& store) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    EXPECT_TRUE(text.ok());
    if (!text.ok()) {
        return {};
    }
    const Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(text.value());
    EXPECT_TRUE(record.ok());
    return record.ok() ? record.value() : confstore::ApplyRecord{};
}

template <typename Entry>
std::size_t count_of(const std::vector<confstore::HistoryEntry>& entries,
                     VersionNumber version) {
    return static_cast<std::size_t>(
        std::ranges::count_if(entries, [version](const auto& entry) {
            const auto* found = std::get_if<Entry>(&entry);
            return found != nullptr && found->version == version;
        }));
}

std::vector<std::string> names_in(const fs::path& dir) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Past the rename of `active`: the new version is active, and its apply
// waits for `--observe` (13.5).
void expect_new_active(const confstore::Store& store, const fs::path& root) {
    EXPECT_EQ(names_in(root / "versions"),
              (std::vector<std::string>{"1", "2"}));
    const confstore::ApplyRecord apply = apply_of(store);
    EXPECT_EQ(apply.version, 2U);
    EXPECT_EQ(apply.state, confstore::ApplyState::STARTED);
    EXPECT_EQ(count_of<confstore::StartedEntry>(history_of(store), 2), 1U);
}

// Before it: the old version alone, and version 2 recorded `not applied`
// exactly when its `started` entry was written.
void expect_old_active(const confstore::Store& store, const fs::path& root) {
    EXPECT_EQ(names_in(root / "versions"), std::vector<std::string>{"1"});
    const std::vector<confstore::HistoryEntry> history = history_of(store);
    EXPECT_EQ(count_of<confstore::ResultEntry>(history, 2),
              count_of<confstore::StartedEntry>(history, 2));
    const confstore::ApplyRecord apply = apply_of(store);
    EXPECT_EQ(apply.state, apply.version == 2
                               ? confstore::ApplyState::NOT_APPLIED
                               : confstore::ApplyState::APPLIED);
}

// After a commit of version 2 that was stopped and recovered: `active`
// names a whole version, the old or the new one, and nothing is left over.
// Returns the version active.
VersionNumber expect_whole(const confstore::Store& store,
                           const fs::path& root) {
    EXPECT_FALSE(fs::exists(root / "apply.json.tmp"));
    EXPECT_FALSE(fs::exists(root / "active.tmp"));
    const Result<confstore::Version> active = store.open_active();
    EXPECT_TRUE(active.ok());
    const VersionNumber number = active.ok() ? active.value().number : 0;
    if (number == 2) {
        expect_new_active(store, root);
    } else {
        EXPECT_EQ(number, 1U);
        expect_old_active(store, root);
    }
    return number;
}

// In one process: version 1 committed and applied, then the commit of
// version 2 stopped after `steps` calls.
void stop_commit(const fs::path& root, std::size_t steps) {
    const OpenStore before(root, "before");
    ASSERT_TRUE(before.ok());
    prepare(before.store(), before.lock());
    CrashingOps ops(steps);
    static_cast<void>(commit(before.store(), before.lock(),
                             sample_request(HASH_B), owner(), ops));
}

// The commit of version 2 stopped after `steps` calls, then a recovery.
void expect_whole_after_cut(std::size_t steps) {
    SCOPED_TRACE("stopped after " + std::to_string(steps) + " steps");
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-cut-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    stop_commit(root, steps);
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    // The store takes the next commit, once an apply that `active` reached
    // has its result (`--observe`, 13.5).
    const VersionNumber active = expect_whole(next.store(), root);
    const Result<VersionNumber> committed =
        commit(next.store(), next.lock(), sample_request(HASH_B), owner());
    if (active == 2) {
        EXPECT_EQ(committed.status().code(), StatusCode::FAILED_PRECONDITION);
    } else {
        EXPECT_TRUE(committed.ok());
    }
}

// The calls of a whole commit of version 2.
std::size_t commit_steps() {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-count-");
    if (!temp.has_value()) {
        return 0;
    }
    const OpenStore opened(temp.value().path(), "count");
    if (!opened.ok()) {
        return 0;
    }
    prepare(opened.store(), opened.lock());
    CrashingOps ops;
    if (!commit(opened.store(), opened.lock(), sample_request(HASH_B), owner(),
                ops)
             .ok()) {
        return 0;
    }
    return ops.steps();
}

TEST(PowerCut, EveryStepOfACommitLeavesAWholeStore) {
    const std::size_t total = commit_steps();
    ASSERT_GT(total, 0U);
    for (std::size_t steps = 0; steps <= total; ++steps) {
        expect_whole_after_cut(steps);
    }
}

// The two states a recovery acts on: a commit cut after `apply.json` was
// written `started` and before `active` moved; and a switch back left
// `reverting` with `active` still on the refused version.
enum class Scenario : std::uint8_t { NOT_APPLIED, REVERTING };

void make_scenario(const confstore::Store& store,
                   const confstore::StoreLock& lock, Scenario scenario) {
    prepare(store, lock);
    CrashingOps ops;
    ops.fail_once("make_link active.tmp");
    static_cast<void>(
        commit(store, lock, sample_request(HASH_B), owner(), ops));
    if (scenario == Scenario::REVERTING) {
        ASSERT_TRUE(switch_active(store, lock, 2).ok());
        confstore::ApplyRecord record = apply_of(store);
        record.state = confstore::ApplyState::REVERTING;
        record.revert_to = 1;
        ASSERT_TRUE(write_apply(store, lock, record, owner()).ok());
    }
}

// In one process: `scenario` made, then a recovery stopped after `steps`
// calls.
void stop_recovery(const fs::path& root, Scenario scenario, std::size_t steps) {
    const OpenStore before(root, "before");
    ASSERT_TRUE(before.ok());
    make_scenario(before.store(), before.lock(), scenario);
    CrashingOps ops(steps);
    static_cast<void>(
        recover(before.store(), before.lock(), NOW_MS, owner(), ops));
}

// Recovery stopped after `steps` calls, then a whole recovery: version 1
// active, a final `apply.json`, and one result for version 2.
void expect_recovery_repeats(Scenario scenario, std::size_t steps) {
    SCOPED_TRACE("recovery stopped after " + std::to_string(steps) + " steps");
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-again-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    stop_recovery(root, scenario, steps);
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    const Result<VersionNumber> active = next.store().active_number();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value(), 1U);
    EXPECT_EQ(count_of<confstore::ResultEntry>(history_of(next.store()), 2),
              1U);
    EXPECT_TRUE(confstore::is_result(apply_of(next.store()).state));
}

// The calls of a whole recovery of `scenario`.
std::size_t recovery_steps(Scenario scenario) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-count-");
    if (!temp.has_value()) {
        return 0;
    }
    const OpenStore opened(temp.value().path(), "count");
    if (!opened.ok()) {
        return 0;
    }
    make_scenario(opened.store(), opened.lock(), scenario);
    CrashingOps ops;
    if (!recover(opened.store(), opened.lock(), NOW_MS, owner(), ops).ok()) {
        return 0;
    }
    return ops.steps();
}

TEST(PowerCut, ACutRecoveryIsRepeatedAndWritesOneResult) {
    for (const Scenario scenario :
         {Scenario::NOT_APPLIED, Scenario::REVERTING}) {
        const std::size_t total = recovery_steps(scenario);
        ASSERT_GT(total, 0U);
        for (std::size_t steps = 0; steps <= total; ++steps) {
            expect_recovery_repeats(scenario, steps);
        }
    }
}

}  // namespace
}  // namespace scada::confcommit
