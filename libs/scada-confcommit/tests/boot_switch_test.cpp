// The switch back at boot of a version scada-tagd refused (configuration
// schemas 0.16, 13.5; decision D-215): its order of writes, once per boot,
// a failed history entry that moves nothing, its refusals, and what
// recovery and retention do with it.

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace scada::confcommit {
namespace {

using test_support::between;
using test_support::COMMIT_MS;
using test_support::CrashingOps;
using test_support::HASH_A;
using test_support::HASH_B;
using test_support::place_of;
using test_support::results_of;
using test_support::sample_request;
using test_support::StoreFixture;

constexpr std::string_view BOOT = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr std::string_view NEXT_BOOT = "1f8fad5b-d9cb-469f-a165-70867728950e";
constexpr std::int64_t BOOT_MS = COMMIT_MS + 3'600'000;
constexpr VersionNumber NO_SUCH_VERSION = 7;
// The observer's 30 s.
constexpr std::int64_t OBSERVED_MS = 30'000;

// The `switch_back` entries of `history`.
std::vector<confstore::SwitchBackEntry> switch_backs(
    const std::vector<confstore::HistoryEntry>& history) {
    std::vector<confstore::SwitchBackEntry> found;
    for (const confstore::HistoryEntry& entry : history) {
        if (const auto* back =
                std::get_if<confstore::SwitchBackEntry>(&entry)) {
            found.push_back(*back);
        }
    }
    return found;
}

// Version 1 applied; version 2 committed and recorded `incomplete` (a hung
// scada-tagd, 13.5), so its result is final and `active` names it.
class BootSwitch : public StoreFixture {
protected:
    void SetUp() override {
        StoreFixture::SetUp();
        ASSERT_EQ(commit_ok(sample_request(HASH_A)), 1U);
        mark_applied(1);
        ASSERT_EQ(commit_ok(sample_request(HASH_B, "the refused one")), 2U);
        confstore::ApplyRecord record = apply();
        record.state = confstore::ApplyState::INCOMPLETE;
        record.finished_ms = COMMIT_MS + OBSERVED_MS;
        ASSERT_TRUE(record_apply_result(store(), lock(), record, owner()).ok());
    }

    [[nodiscard]] static BootSwitchRequest request(
        std::string_view boot = BOOT) {
        return BootSwitchRequest{.refused = 2,
                                 .target = 1,
                                 .boot_id = std::string(boot),
                                 .now_ms = BOOT_MS,
                                 .before_first_write = {}};
    }

    [[nodiscard]] VersionNumber active() const {
        const Result<VersionNumber> number = store().active_number();
        EXPECT_TRUE(number.ok());
        return number.ok() ? number.value() : 0;
    }

    // Nothing written: version 2 active, `apply.json` and the history as
    // they were.
    void expect_untouched(
        const confstore::ApplyRecord& before,
        const std::vector<confstore::HistoryEntry>& history_before) const {
        EXPECT_EQ(active(), 2U);
        EXPECT_EQ(apply(), before);
        EXPECT_EQ(history(), history_before);
    }
};

TEST_F(BootSwitch, ItMovesActiveAndRecordsIt) {
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), request(), owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().moved);
    EXPECT_EQ(active(), 1U);
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, confstore::ApplyState::SWITCHED_BACK);
    EXPECT_EQ(record.version, 2U);
    EXPECT_EQ(record.revert_to, 1U);
    EXPECT_EQ(record.boot_id, std::string(BOOT));
    EXPECT_EQ(record.finished_ms, BOOT_MS);
    const std::vector<confstore::SwitchBackEntry> backs =
        switch_backs(history());
    ASSERT_EQ(backs.size(), 1U);
    EXPECT_EQ(backs[0].refused, 2U);
    EXPECT_EQ(backs[0].target, 1U);
    EXPECT_EQ(backs[0].boot_id, BOOT);
    EXPECT_EQ(backs[0].reason, BOOT_SWITCH_REASON);
    // The refused version's result is final and stays as it was.
    const std::vector<confstore::ResultEntry> results =
        results_of(history(), 2);
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].result, confstore::ApplyState::INCOMPLETE);
    // The refused version stays on disk.
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
    const Result<std::optional<VersionNumber>> good =
        last_good_version(store(), 2);
    ASSERT_TRUE(good.ok());
    EXPECT_EQ(good.value(), 1U);
}

// apply.json reverting_at_boot, the history entry, active, apply.json
// switched_back: each synced before the next (13.5).
TEST_F(BootSwitch, TheWritesComeInTheOrderOf13_5) {
    CrashingOps ops;
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), request(), owner(), ops);
    ASSERT_TRUE(outcome.ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::ptrdiff_t reverting =
        place_of(calls, "rename apply.json.tmp apply.json");
    const std::ptrdiff_t entry = place_of(calls, "sync history", reverting);
    const std::ptrdiff_t moved =
        place_of(calls, "rename active.tmp active", entry);
    const std::ptrdiff_t done =
        place_of(calls, "rename apply.json.tmp apply.json", moved);
    EXPECT_LT(reverting, entry);
    EXPECT_LT(entry, moved);
    EXPECT_LT(moved, done);
}

// Once per boot: the entry of this boot is found, nothing is written, even
// when active names the refused version again.
TEST_F(BootSwitch, ItRunsOncePerBoot) {
    ASSERT_TRUE(switch_back_at_boot(store(), lock(), request(), owner()).ok());
    const Result<bool> this_boot = switched_back_in_boot(store(), BOOT);
    ASSERT_TRUE(this_boot.ok());
    EXPECT_TRUE(this_boot.value());
    const Result<bool> next_boot = switched_back_in_boot(store(), NEXT_BOOT);
    ASSERT_TRUE(next_boot.ok());
    EXPECT_FALSE(next_boot.value());
    ASSERT_TRUE(switch_active(store(), lock(), 2).ok());
    const Result<BootSwitchOutcome> again =
        switch_back_at_boot(store(), lock(), request(), owner());
    ASSERT_TRUE(again.ok());
    EXPECT_TRUE(again.value().already_done);
    EXPECT_FALSE(again.value().moved);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(history()).size(), 1U);
    // Another boot may switch again.
    const Result<BootSwitchOutcome> next =
        switch_back_at_boot(store(), lock(), request(NEXT_BOOT), owner());
    ASSERT_TRUE(next.ok());
    EXPECT_TRUE(next.value().moved);
    EXPECT_EQ(switch_backs(history()).size(), 2U);
}

// No audit, no action (the owner's ruling of 2026-12-03): a history entry
// that cannot be written moves nothing, and apply.json is written back.
TEST_F(BootSwitch, AFailedHistoryEntryMovesNothing) {
    const confstore::ApplyRecord before = apply();
    CrashingOps ops;
    ops.fail_once("open_append history");
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), request(), owner(), ops);
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().history_failed);
    EXPECT_FALSE(outcome.value().moved);
    EXPECT_FALSE(outcome.value().history_status.ok());
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(apply(), before);
    EXPECT_TRUE(switch_backs(history()).empty());
}

// At most one switch back per boot, whichever version (13.5, the 0.16
// erratum): the target refused in the same boot is not switched back.
TEST_F(BootSwitch, ASecondRefusalInTheSameBootWritesNothing) {
    ASSERT_TRUE(switch_back_at_boot(store(), lock(), request(), owner()).ok());
    ASSERT_EQ(active(), 1U);
    ASSERT_EQ(commit_ok(sample_request(HASH_A, "a third")), 3U);
    mark_applied(3);
    const confstore::ApplyRecord before = apply();
    const std::vector<confstore::HistoryEntry> history_before = history();
    BootSwitchRequest third = request();
    third.refused = 3;
    third.target = 1;
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), third, owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().already_done);
    EXPECT_FALSE(outcome.value().moved);
    EXPECT_EQ(active(), 3U);
    EXPECT_EQ(apply(), before);
    EXPECT_EQ(history(), history_before);
}

// Every check comes before the first write (13.5, the 0.16 erratum): a
// generation that exists at the decision withholds the switch back, and
// nothing is written, not even `reverting_at_boot` or the entry.
TEST_F(BootSwitch, AGenerationAtTheDecisionWritesNothing) {
    const confstore::ApplyRecord before = apply();
    const std::vector<confstore::HistoryEntry> history_before = history();
    BootSwitchRequest stopped = request();
    stopped.before_first_write = [] {
        return Status(StatusCode::FAILED_PRECONDITION, "a generation exists");
    };
    CrashingOps ops;
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), stopped, owner(), ops);
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().withheld);
    EXPECT_EQ(outcome.value().withheld_status.message(), "a generation exists");
    EXPECT_FALSE(outcome.value().moved);
    expect_untouched(before, history_before);
    const std::vector<std::string>& calls = ops.calls();
    EXPECT_FALSE(between(calls, 0, static_cast<std::ptrdiff_t>(calls.size()),
                         "rename apply.json.tmp apply.json"));
}

// A target gone (retention removed it): no target, nothing written.
TEST_F(BootSwitch, AMissingTargetWritesNothing) {
    ASSERT_TRUE(remove_version(store(), lock(), 1).ok());
    const confstore::ApplyRecord before = apply();
    const std::vector<confstore::HistoryEntry> history_before = history();
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), request(), owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().no_target);
    EXPECT_FALSE(outcome.value().moved);
    expect_untouched(before, history_before);
}

// Once `reverting_at_boot` is written, steps 2 to 4 complete: a generation
// that appears after the decision does not stop the move (13.5).
TEST_F(BootSwitch, OnceDecidedItCompletes) {
    int looks = 0;
    BootSwitchRequest counted = request();
    // No generation at the decision; one from the first look on.
    counted.before_first_write = [&looks] {
        return looks++ == 0 ? Status{}
                            : Status(StatusCode::FAILED_PRECONDITION,
                                     "a generation exists");
    };
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), counted, owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().moved);
    EXPECT_EQ(looks, 1);
    EXPECT_EQ(active(), 1U);
    EXPECT_EQ(switch_backs(history()).size(), 1U);
}

TEST_F(BootSwitch, WhatItRefuses) {
    BootSwitchRequest same = request();
    same.target = 2;
    EXPECT_EQ(
        switch_back_at_boot(store(), lock(), same, owner()).status().code(),
        StatusCode::INVALID_ARGUMENT);
    const BootSwitchRequest bad_boot = request("not a boot id");
    EXPECT_EQ(
        switch_back_at_boot(store(), lock(), bad_boot, owner()).status().code(),
        StatusCode::INVALID_ARGUMENT);
    // A target that does not exist is no target, an outcome, not an error.
    BootSwitchRequest gone = request();
    gone.target = NO_SUCH_VERSION;
    const Result<BootSwitchOutcome> no_target =
        switch_back_at_boot(store(), lock(), gone, owner());
    ASSERT_TRUE(no_target.ok());
    EXPECT_TRUE(no_target.value().no_target);
    BootSwitchRequest not_active = request();
    not_active.refused = 1;
    not_active.target = 2;
    EXPECT_EQ(switch_back_at_boot(store(), lock(), not_active, owner())
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(active(), 2U);
    EXPECT_TRUE(switch_backs(history()).empty());
}

TEST_F(BootSwitch, AnUnfinishedApplyIsNotSwitchedBack) {
    confstore::ApplyRecord started = apply();
    started.state = confstore::ApplyState::STARTED;
    started.finished_ms.reset();
    started.reports.clear();
    ASSERT_TRUE(write_apply(store(), lock(), started, owner()).ok());
    EXPECT_EQ(switch_back_at_boot(store(), lock(), request(), owner())
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
}

// A switch back cut after reverting_at_boot is finished by recovery: the
// entry, active, switched_back; a second recovery writes nothing more.
TEST_F(BootSwitch, RecoveryFinishesAnUnfinishedSwitch) {
    CrashingOps ops;
    ops.fail_next_after("rename apply.json.tmp apply.json");
    static_cast<void>(
        switch_back_at_boot(store(), lock(), request(), owner(), ops));
    ASSERT_EQ(apply().state, confstore::ApplyState::REVERTING_AT_BOOT);
    ASSERT_EQ(active(), 2U);
    ASSERT_TRUE(recover(store(), lock(), BOOT_MS, owner()).ok());
    EXPECT_EQ(active(), 1U);
    EXPECT_EQ(apply().state, confstore::ApplyState::SWITCHED_BACK);
    EXPECT_EQ(switch_backs(history()).size(), 1U);
    ASSERT_TRUE(recover(store(), lock(), BOOT_MS, owner()).ok());
    EXPECT_EQ(switch_backs(history()).size(), 1U);
}

// switched_back is final: a commit goes on after it; reverting_at_boot is
// not, and a commit's recovery finishes it first.
TEST_F(BootSwitch, ACommitFollowsASwitchBack) {
    ASSERT_TRUE(switch_back_at_boot(store(), lock(), request(), owner()).ok());
    EXPECT_EQ(commit_ok(sample_request(HASH_B, "fixed")), 3U);
}

// Retention keeps the target of an unfinished switch back, and always the
// newest applied or late version (13.2, 0.16).
TEST_F(BootSwitch, RetentionKeepsTheTarget) {
    CrashingOps ops;
    ops.fail_next_after("rename apply.json.tmp apply.json");
    static_cast<void>(
        switch_back_at_boot(store(), lock(), request(), owner(), ops));
    ASSERT_EQ(apply().state, confstore::ApplyState::REVERTING_AT_BOOT);
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), 1, std::string(HASH_B));
    ASSERT_TRUE(removed.ok());
    EXPECT_TRUE(removed.value().empty());
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

// The C++ review of PR 270: the target of an unfinished switch back is kept
// for its own sake, not only as the newest applied version. Version 2
// applied after all and version 3 refused; the switch back names version 1,
// which nothing else keeps.
TEST_F(BootSwitch, RetentionKeepsTheTargetOfAnUnfinishedSwitchBack) {
    mark_applied(2);
    ASSERT_EQ(commit_ok(sample_request(HASH_A, "a third")), 3U);
    confstore::ApplyRecord record = apply();
    record.state = confstore::ApplyState::INCOMPLETE;
    record.finished_ms = COMMIT_MS + OBSERVED_MS;
    ASSERT_TRUE(record_apply_result(store(), lock(), record, owner()).ok());
    BootSwitchRequest older = request();
    older.refused = 3;
    older.target = 1;
    CrashingOps ops;
    ops.fail_next_after("rename apply.json.tmp apply.json");
    static_cast<void>(
        switch_back_at_boot(store(), lock(), older, owner(), ops));
    ASSERT_EQ(apply().state, confstore::ApplyState::REVERTING_AT_BOOT);
    ASSERT_EQ(apply().revert_to, 1U);
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), 1, std::string(HASH_B));
    ASSERT_TRUE(removed.ok()) << removed.status().message();
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2", "3"}));
}

// A finisher whose own `switch_back` entry cannot be written says so in the
// report, not only in its message (the C++ review of PR 270): `--observe`
// exits 5 on the field; any other error leaves it unset.
TEST_F(BootSwitch, AnUnrecordedFinisherIsMarkedInTheReport) {
    CrashingOps cut;
    cut.fail_next_after("rename apply.json.tmp apply.json");
    static_cast<void>(
        switch_back_at_boot(store(), lock(), request(), owner(), cut));
    ASSERT_EQ(apply().state, confstore::ApplyState::REVERTING_AT_BOOT);
    CrashingOps ops;
    ops.fail_once("open_append history");
    RecoveryReport report;
    EXPECT_FALSE(
        recover_into(store(), lock(), BOOT_MS, owner(), true, report, ops)
            .ok());
    EXPECT_TRUE(report.boot_switch_not_recorded);
    EXPECT_EQ(active(), 2U);
    // The next recovery finishes it, and nothing is marked.
    RecoveryReport done;
    ASSERT_TRUE(
        recover_into(store(), lock(), BOOT_MS, owner(), true, done).ok());
    EXPECT_FALSE(done.boot_switch_not_recorded);
    EXPECT_EQ(done.switched_back_to, 1U);
    EXPECT_EQ(active(), 1U);
}

// Versions 3 and 4 applied after the fixture's 1 (applied) and 2
// (incomplete); version 4, active, refused at this boot and switched back
// to 3, the newest version that may be a target.
class SkipRefused : public BootSwitch {
protected:
    void SetUp() override {
        BootSwitch::SetUp();
        ASSERT_EQ(commit_ok(sample_request(HASH_A, "three")), 3U);
        mark_applied(3);
        ASSERT_EQ(commit_ok(sample_request(HASH_B, "four")), 4U);
        mark_applied(4);
        BootSwitchRequest four = request();
        four.refused = 4;
        four.target = target_other_than(4);
        ASSERT_EQ(four.target, 3U);
        const Result<BootSwitchOutcome> outcome =
            switch_back_at_boot(store(), lock(), four, owner());
        ASSERT_TRUE(outcome.ok() && outcome.value().moved);
    }

    [[nodiscard]] VersionNumber target_other_than(VersionNumber refused) {
        const Result<std::optional<VersionNumber>> target =
            last_good_version(store(), refused);
        EXPECT_TRUE(target.ok());
        return target.ok() ? target.value().value_or(0) : 0;
    }
};

// The owner's ruling (a) of 2026-12-03 (0.17): version 3 refused at the
// next boot does not go back to 4, which was refused before, but to the
// newest version never refused, 1 (2 was incomplete). With 0.16's rule the
// two would alternate at each boot.
TEST_F(SkipRefused, AVersionRefusedAtBootIsNeverATargetAgain) {
    EXPECT_EQ(target_other_than(3), 1U);
    BootSwitchRequest three = request(NEXT_BOOT);
    three.refused = 3;
    three.target = target_other_than(3);
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), three, owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().moved);
    EXPECT_EQ(active(), 1U);
}

// The same, with version 1 gone: no target, and nothing is written (13.5:
// `--observe` exits 3).
TEST_F(SkipRefused, WithTheOlderTargetGoneThereIsNoTarget) {
    ASSERT_TRUE(remove_version(store(), lock(), 1).ok());
    BootSwitchRequest three = request(NEXT_BOOT);
    three.refused = 3;
    three.target = target_other_than(3);
    ASSERT_EQ(three.target, 1U);
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), three, owner());
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_TRUE(outcome.value().no_target);
    EXPECT_EQ(active(), 3U);
}

// Retention keeps the target a switch back of the active version would go
// to: 1, older than 4, the newest applied version, which is all 0.16 kept
// as a target. 4 stays as the newest version (`keep` 1), 3 as the active
// one; only 2 goes.
TEST_F(SkipRefused, RetentionKeepsTheTargetNotTheNewestApplied) {
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), 1, std::string(HASH_A));
    ASSERT_TRUE(removed.ok()) << removed.status().message();
    EXPECT_EQ(removed.value(), std::vector<VersionNumber>{2});
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "3", "4"}));
}

// The refused tree committed again is a new version, which may be a target
// once applied.
TEST_F(SkipRefused, TheSameTreeCommittedAgainIsANewTarget) {
    constexpr VersionNumber AGAIN = 5;
    ASSERT_EQ(commit_ok(sample_request(HASH_B, "four again")), AGAIN);
    mark_applied(AGAIN);
    ASSERT_TRUE(switch_active(store(), lock(), 3).ok());
    EXPECT_EQ(target_other_than(3), AGAIN);
}

// History rotation never makes a refused version a target again (13.2,
// 0.17): its result entry is older than any `switch_back` naming it, and
// rotation drops the oldest entries first, so the two leave together.
TEST_F(SkipRefused, RotationNeverMakesARefusedVersionATarget) {
    CrashingOps ops;
    constexpr std::size_t SMALL_HISTORY = 512;
    ops.rotate_history_at(SMALL_HISTORY);
    constexpr int PADDING = 40;
    for (int entry = 0; entry < PADDING; ++entry) {
        confstore::SwitchBackEntry padding{
            .refused = NO_SUCH_VERSION,
            .target = 1,
            .time_ms = BOOT_MS + entry,
            .boot_id = std::string(NEXT_BOOT),
            .reason = std::string(BOOT_SWITCH_REASON)};
        ASSERT_TRUE(
            append_history(store(), lock(), padding, owner(), ops).ok());
        EXPECT_NE(target_other_than(3), 4U) << "after " << entry << " entries";
    }
    // Everything of versions 1 to 4 has rotated out by now: no target.
    EXPECT_EQ(target_other_than(3), 0U);
}

}  // namespace
}  // namespace scada::confcommit
