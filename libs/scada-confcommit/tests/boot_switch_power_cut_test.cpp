// The switch back at boot stopped after each of its calls, as a power cut or
// a kill stops it, then recovery (configuration schemas 0.16, 13.5: a
// power-cut row for each write; decision D-215). The model and its limits
// are in power_cut_support.h.

#include "power_cut_support.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace scada::confcommit::power_cut {
namespace {

constexpr std::string_view BOOT = "0f8fad5b-d9cb-469f-a165-70867728950e";
// The observer's 30 s.
constexpr std::int64_t OBSERVED_MS = 30'000;

// The `switch_back` entries of `history`.
std::size_t switch_back_entries(
    const std::vector<confstore::HistoryEntry>& history) {
    return static_cast<std::size_t>(std::ranges::count_if(
        history, [](const confstore::HistoryEntry& entry) {
            return std::holds_alternative<confstore::SwitchBackEntry>(entry);
        }));
}

// Version 1 applied, version 2 committed and recorded `incomplete`.
void make_refused(const confstore::Store& store,
                  const confstore::StoreLock& lock) {
    prepare(store, lock);
    ASSERT_TRUE(commit(store, lock, sample_request(HASH_B), owner()).ok());
    confstore::ApplyRecord record = apply_of(store);
    record.state = confstore::ApplyState::INCOMPLETE;
    record.finished_ms = COMMIT_MS + OBSERVED_MS;
    ASSERT_TRUE(record_apply_result(store, lock, record, owner()).ok());
}

BootSwitchRequest boot_request() {
    return BootSwitchRequest{.refused = 2,
                             .target = 1,
                             .boot_id = std::string(BOOT),
                             .now_ms = NOW_MS,
                             .before_first_write = {}};
}

// The calls of a whole switch back; with `unrecorded`, of one whose history
// entry fails and whose `apply.json` is written back (status 5).
std::size_t switch_steps(bool unrecorded = false) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-boot-count-");
    if (!temp.has_value()) {
        return 0;
    }
    const OpenStore opened(temp.value().path(), "count");
    if (!opened.ok()) {
        return 0;
    }
    make_refused(opened.store(), opened.lock());
    CrashingOps ops;
    if (unrecorded) {
        ops.fail_once("open_append history");
    }
    const Result<BootSwitchOutcome> outcome = switch_back_at_boot(
        opened.store(), opened.lock(), boot_request(), owner(), ops);
    const bool whole =
        outcome.ok() &&
        (unrecorded ? outcome.value().history_failed : outcome.value().moved);
    return whole ? ops.steps() : 0;
}

// After the cut and a recovery: either nothing moved (version 2 active, its
// record `incomplete`, no entry) or the switch back is whole (version 1
// active, `switched_back`, one entry), never a mix; a second recovery
// changes nothing.
void expect_whole(const confstore::Store& store) {
    const Result<VersionNumber> active = store.active_number();
    ASSERT_TRUE(active.ok());
    const bool moved = active.value() == 1;
    // What the store holds, set against what it must hold either way.
    const std::vector<std::size_t> found = {
        active.value(), static_cast<std::size_t>(apply_of(store).state),
        switch_back_entries(history_of(store)),
        count_of<confstore::ResultEntry>(history_of(store), 2)};
    const std::vector<std::size_t> whole = {
        moved ? 1U : 2U,
        static_cast<std::size_t>(moved ? confstore::ApplyState::SWITCHED_BACK
                                       : confstore::ApplyState::INCOMPLETE),
        moved ? 1U : 0U, 1U};
    EXPECT_EQ(found, whole);
}

void expect_whole_after_cut(std::size_t steps, bool unrecorded = false) {
    SCOPED_TRACE(std::string(unrecorded ? "unrecorded " : "") +
                 "switch back stopped after " + std::to_string(steps) +
                 " steps");
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-boot-cut-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    {
        const OpenStore before(root, "--observe");
        ASSERT_TRUE(before.ok());
        make_refused(before.store(), before.lock());
        CrashingOps ops(steps);
        if (unrecorded) {
            ops.fail_once("open_append history");
        }
        static_cast<void>(switch_back_at_boot(before.store(), before.lock(),
                                              boot_request(), owner(), ops));
    }
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    expect_whole(next.store());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    expect_whole(next.store());
}

TEST(PowerCut, EveryStepOfASwitchBackAtBootLeavesAWholeStore) {
    const std::size_t steps = switch_steps();
    ASSERT_GT(steps, 0U);
    for (std::size_t cut = 0; cut <= steps; ++cut) {
        expect_whole_after_cut(cut);
    }
}

// Status 5 (13.5): the history entry fails, and `apply.json` is written
// back. A cut anywhere on that path, the write-back included, leaves either
// nothing moved or, with `reverting_at_boot` still on disk, a switch back
// the next recovery finishes whole.
TEST(PowerCut, EveryStepOfAnUnrecordedSwitchBackLeavesAWholeStore) {
    const std::size_t steps = switch_steps(/*unrecorded=*/true);
    ASSERT_GT(steps, 0U);
    for (std::size_t cut = 0; cut <= steps; ++cut) {
        expect_whole_after_cut(cut, /*unrecorded=*/true);
    }
}

}  // namespace
}  // namespace scada::confcommit::power_cut
