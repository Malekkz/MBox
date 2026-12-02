// A commit, a recovery and retention stopped after each of their calls, as
// a power cut or a kill stops them, and what the next start finds
// (configuration schemas 13.4, 13.5, conformance test 16; decision D-196).
// The model and its limits are in power_cut_support.h.

#include "power_cut_support.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace scada::confcommit::power_cut {
namespace {

TEST(PowerCut, EveryStepOfACommitLeavesAWholeStore) {
    const std::vector<std::size_t> cuts = commit_cuts(false);
    ASSERT_FALSE(cuts.empty());
    for (const std::size_t steps : cuts) {
        expect_whole_after_cut(steps, false);
    }
}

// A commit of a version a validation left in `versions/2.tmp`
// (`commit_prepared`, D-210), stopped after each of its calls, then the
// next start's recovery: `active` names a whole version, the old or the
// new, and nothing is left over (the review of slice 102d).
TEST(PowerCut, EveryStepOfAPreparedCommitLeavesAWholeStore) {
    std::size_t total = 0;
    {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-count-");
        ASSERT_TRUE(temp.has_value());
        const OpenStore opened(temp.value().path(), "count");
        ASSERT_TRUE(opened.ok());
        prepare(opened.store(), opened.lock());
        test_support::write_prepared(temp.value().path() / "versions", 2, 1,
                                     sample_request(HASH_B));
        CrashingOps ops;
        ASSERT_TRUE(commit_prepared(opened.store(), opened.lock(),
                                    test_support::prepared_of(2), owner(), ops)
                        .ok());
        total = ops.steps();
    }
    ASSERT_GT(total, 0U);
    for (std::size_t steps = 0; steps <= total; ++steps) {
        SCOPED_TRACE("stopped after " + std::to_string(steps) + " steps");
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-cut-");
        ASSERT_TRUE(temp.has_value());
        const fs::path root = temp.value().path();
        {
            const OpenStore before(root, "before");
            ASSERT_TRUE(before.ok());
            prepare(before.store(), before.lock());
            test_support::write_prepared(root / "versions", 2, 1,
                                         sample_request(HASH_B));
            CrashingOps ops(steps);
            static_cast<void>(commit_prepared(before.store(), before.lock(),
                                              test_support::prepared_of(2),
                                              owner(), ops));
        }
        const OpenStore next(root, "--recover");
        ASSERT_TRUE(next.ok());
        ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
        const VersionNumber active = expect_whole(next.store(), root);
        if (active == 2) {
            continue;
        }
        // Back on the old version, the store takes the next commit.
        EXPECT_TRUE(
            commit(next.store(), next.lock(), sample_request(HASH_B), owner())
                .ok());
    }
}

// The states a recovery acts on: a commit cut after `apply.json` was
// written `started` and before `active` moved; a switch back left
// `reverting` with `active` still on the refused version; a `started` entry
// whose sync failed; and one followed by a failed write of `apply.json`.
enum class Scenario : std::uint8_t {
    NOT_APPLIED,
    REVERTING,
    HISTORY_SYNC_FAILED,
    APPLY_WRITE_FAILED
};

const char* failing_call(Scenario scenario) {
    switch (scenario) {
        case Scenario::HISTORY_SYNC_FAILED:
            return "sync history";
        case Scenario::APPLY_WRITE_FAILED:
            return "create apply.json.tmp";
        case Scenario::NOT_APPLIED:
        case Scenario::REVERTING:
            break;
    }
    return "make_link active.tmp";
}

void make_scenario(const confstore::Store& store,
                   const confstore::StoreLock& lock, Scenario scenario) {
    prepare(store, lock);
    CrashingOps ops;
    ops.fail_once(failing_call(scenario));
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
        recover(before.store(), before.lock(), NOW_MS, owner(), true, ops));
}

// The versions a whole recovery of `scenario` leaves: the refused version
// stays after a switch back (13.5); one that never ran is removed.
std::vector<std::string> versions_after(Scenario scenario) {
    if (scenario == Scenario::REVERTING) {
        return {"1", "2"};
    }
    return {"1"};
}

// After a whole recovery: version 1 active, one result for version 2, a
// final `apply.json`.
void expect_recovered(const confstore::Store& store, const fs::path& root,
                      Scenario scenario) {
    const Result<VersionNumber> active = store.active_number();
    EXPECT_TRUE(active.ok());
    EXPECT_EQ(active.ok() ? active.value() : 0, 1U);
    EXPECT_EQ(count_of<confstore::ResultEntry>(history_of(store), 2), 1U);
    EXPECT_TRUE(confstore::is_result(apply_of(store).state));
    EXPECT_EQ(names_in(root / "versions"), versions_after(scenario));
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
    expect_recovered(next.store(), root, scenario);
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
    if (!recover(opened.store(), opened.lock(), NOW_MS, owner(), true, ops)
             .ok()) {
        return 0;
    }
    return ops.steps();
}

TEST(PowerCut, ACutRecoveryIsRepeatedAndWritesOneResult) {
    for (const Scenario scenario :
         {Scenario::NOT_APPLIED, Scenario::REVERTING,
          Scenario::HISTORY_SYNC_FAILED, Scenario::APPLY_WRITE_FAILED}) {
        SCOPED_TRACE("scenario " + std::to_string(static_cast<int>(scenario)));
        const std::size_t total = recovery_steps(scenario);
        ASSERT_GT(total, 0U);
        for (std::size_t steps = 0; steps <= total; ++steps) {
            expect_recovery_repeats(scenario, steps);
        }
    }
}

// Versions 1 to 3 committed and applied, then retention to the newest
// stopped after `steps` calls; `steps` empty runs it whole. Returns the
// calls made.
std::size_t stop_retention(const fs::path& root,
                           std::optional<std::size_t> steps) {
    const OpenStore before(root, "before");
    EXPECT_TRUE(before.ok());
    if (!before.ok()) {
        return 0;
    }
    prepare(before.store(), before.lock());
    for (VersionNumber version = 2; version <= 3; ++version) {
        const Result<CommitOutcome> outcome = commit(
            before.store(), before.lock(), sample_request(HASH_B), owner());
        EXPECT_TRUE(outcome.ok());
        confstore::ApplyRecord record = apply_of(before.store());
        record.state = confstore::ApplyState::APPLIED;
        record.finished_ms = COMMIT_MS + 1;
        EXPECT_TRUE(
            write_apply(before.store(), before.lock(), record, owner()).ok());
        confstore::ResultEntry result;
        result.version = version;
        result.time_ms = COMMIT_MS + 1;
        result.result = confstore::ApplyState::APPLIED;
        EXPECT_TRUE(
            append_history(before.store(), before.lock(), result, owner())
                .ok());
    }
    CrashingOps ops(steps);
    static_cast<void>(
        apply_retention(before.store(), before.lock(), 1, "", ops));
    return ops.steps();
}

// Retention stopped after `steps` calls, then a recovery and a whole
// retention: the newest version alone, nothing left over.
void expect_retention_finished(std::size_t steps) {
    SCOPED_TRACE("retention stopped after " + std::to_string(steps) + " steps");
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-retain-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    stop_retention(root, steps);
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    ASSERT_TRUE(apply_retention(next.store(), next.lock(), 1, "").ok());
    EXPECT_EQ(names_in(root / "versions"), std::vector<std::string>{"3"});
}

TEST(PowerCut, ACutRetentionIsFinishedByTheNextOne) {
    std::optional<test::TempDirectory> counted =
        test::TempDirectory::create("scada-confcommit-count-");
    if (!counted.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::size_t total = stop_retention(counted.value().path(), {});
    ASSERT_GT(total, 0U);
    for (std::size_t steps = 0; steps <= total; ++steps) {
        expect_retention_finished(steps);
    }
}

}  // namespace
}  // namespace scada::confcommit::power_cut
