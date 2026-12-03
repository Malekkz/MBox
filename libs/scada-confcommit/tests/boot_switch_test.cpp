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
                                 .before_move = {}};
    }

    [[nodiscard]] VersionNumber active() const {
        const Result<VersionNumber> number = store().active_number();
        EXPECT_TRUE(number.ok());
        return number.ok() ? number.value() : 0;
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
    const Result<bool> this_boot = switched_back_in_boot(store(), 2, BOOT);
    ASSERT_TRUE(this_boot.ok());
    EXPECT_TRUE(this_boot.value());
    const Result<bool> next_boot = switched_back_in_boot(store(), 2, NEXT_BOOT);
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

// A generation that exists at the last look stops the move.
TEST_F(BootSwitch, TheLastLookBeforeTheMoveStopsIt) {
    const confstore::ApplyRecord before = apply();
    BootSwitchRequest stopped = request();
    stopped.before_move = [] {
        return Status(StatusCode::FAILED_PRECONDITION, "a generation exists");
    };
    const Result<BootSwitchOutcome> outcome =
        switch_back_at_boot(store(), lock(), stopped, owner());
    EXPECT_EQ(outcome.status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(apply(), before);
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
    BootSwitchRequest gone = request();
    gone.target = NO_SUCH_VERSION;
    EXPECT_EQ(
        switch_back_at_boot(store(), lock(), gone, owner()).status().code(),
        StatusCode::FAILED_PRECONDITION);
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

}  // namespace
}  // namespace scada::confcommit
