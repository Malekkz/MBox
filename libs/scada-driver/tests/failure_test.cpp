// Failure accounting (driver interface contract 7.4; conformance test 15,
// the accounting half): demotion after `demote_after` failed requests,
// grace, a shared count per unit id, probes at `backoff` doubling to
// `backoff_max`, recovery.

#include "scada/driver/failure.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the counts, unit ids and times are the test data, each worked out by hand beside the rule it checks

constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::uint32_t FIRST = 0;
constexpr std::uint32_t SECOND_DEVICE = 1;
constexpr std::uint32_t OTHER_UNIT = 2;

FailureTracker tracker(std::vector<FailureTracker::Device> devices) {
    FailureTracker out(std::move(devices));
    out.connected(0);
    return out;
}

FailureRules rules(std::uint8_t demote_after = 3, std::int64_t grace_ns = 0) {
    return FailureRules{.demote_after = demote_after,
                        .backoff_ns = 10 * SECOND,
                        .backoff_max_ns = 35 * SECOND,
                        .startup_grace_ns = grace_ns};
}

void fail(FailureTracker& tracked, std::uint32_t device, int times,
          std::int64_t at_ns) {
    for (int index = 0; index < times; ++index) {
        (void)tracked.request_ended(device, RequestEnd::FAILED, at_ns);
    }
}

TEST(Failure, ADeviceIsDemotedAfterDemoteAfterFailedRequests) {
    FailureTracker tracked = tracker({{.unit_id = 1, .rules = rules()}});
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    fail(tracked, FIRST, 2, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.failures(FIRST), 2U);
    EXPECT_TRUE(tracked.request_ended(FIRST, RequestEnd::FAILED, SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 11 * SECOND);
    EXPECT_FALSE(tracked.polled(FIRST));
}

TEST(Failure, TheEpochMovesAtEveryChangeOfStateAndAtNothingElse) {
    // D-181: what check 8 reads with the state and an order is checked
    // against at execution. Failures that demote nothing, and a reconnect
    // within `connect_timeout` (resumed), keep it.
    FailureTracker tracked = tracker(
        {{.unit_id = 1, .rules = rules()}, {.unit_id = 2, .rules = rules()}});
    const std::uint64_t start = tracked.epoch(FIRST);
    EXPECT_EQ(start, 1U);  // CONNECTING, then INITIALISING at the connect
    fail(tracked, FIRST, 2, SECOND);
    EXPECT_EQ(tracked.epoch(FIRST), start);
    fail(tracked, FIRST, 1, SECOND);  // demoted
    EXPECT_EQ(tracked.epoch(FIRST), start + 1);
    EXPECT_EQ(tracked.epoch(SECOND_DEVICE), 1U);  // its own
    tracked.resumed();
    EXPECT_EQ(tracked.epoch(FIRST), start + 1);
    tracked.lost();  // CONNECTING
    EXPECT_EQ(tracked.epoch(FIRST), start + 2);
    EXPECT_EQ(tracked.epoch(SECOND_DEVICE), 2U);
    tracked.connected(2 * SECOND);  // DEMOTED again, kept across the loss
    EXPECT_EQ(tracked.epoch(FIRST), start + 3);
    EXPECT_EQ(tracked.epoch(99), 0U);  // no such device
}

TEST(Failure, AnAnswerEmptiesTheCountAndBusyCountsNeitherWay) {
    FailureTracker tracked = tracker({{.unit_id = 1, .rules = rules()}});
    fail(tracked, FIRST, 2, SECOND);
    (void)tracked.request_ended(FIRST, RequestEnd::NOT_COUNTED, SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 2U);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
    fail(tracked, FIRST, 2, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
}

TEST(Failure, FailuresWithinStartupGraceDoNotCount) {
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules(3, 5 * SECOND)}});
    fail(tracked, FIRST, 10, 4 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    fail(tracked, FIRST, 3, 5 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
}

TEST(Failure, DevicesSharingAUnitIdShareOneCount) {
    // Two slices of one gateway unit, and a device on another unit: the
    // dead unit costs demote_after requests once, for both slices.
    FailureTracker tracked = tracker({{.unit_id = 7, .rules = rules()},
                                      {.unit_id = 7, .rules = rules()},
                                      {.unit_id = 8, .rules = rules()}});
    (void)tracked.request_ended(FIRST, RequestEnd::FAILED, SECOND);
    (void)tracked.request_ended(SECOND_DEVICE, RequestEnd::FAILED, SECOND);
    EXPECT_EQ(tracked.failures(SECOND_DEVICE), 2U);
    (void)tracked.request_ended(FIRST, RequestEnd::FAILED, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.state(OTHER_UNIT), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.failures(OTHER_UNIT), 0U);
}

TEST(Failure, ProbesBackOffDoublingToTheMaximumThenRecover) {
    FailureTracker tracked = tracker({{.unit_id = 1, .rules = rules(1)}});
    fail(tracked, FIRST, 1, 0);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 10 * SECOND);
    tracked.probe_ended(FIRST, false, 10 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 30 * SECOND);  // 20 s back-off
    tracked.probe_ended(FIRST, false, 30 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 65 * SECOND);  // 35 s: the maximum
    tracked.probe_ended(FIRST, false, 65 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 100 * SECOND);
    tracked.probe_ended(FIRST, true, 100 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    // Demoted again before any poll answered: the back-off is kept (Q3).
    fail(tracked, FIRST, 1, 150 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 185 * SECOND);
    tracked.probe_ended(FIRST, true, 185 * SECOND);
    // A poll answers: the back-off is `backoff` again.
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 186 * SECOND);
    fail(tracked, FIRST, 1, 200 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 210 * SECOND);
}

TEST(Failure, ALostConnectionAndADisabledDevice) {
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules()},
                 {.unit_id = 2, .rules = rules(), .enabled = false}});
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DISABLED);
    tracked.lost();
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::CONNECTING);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DISABLED);
    // A request of a device that is not polled changes nothing.
    EXPECT_FALSE(tracked.request_ended(FIRST, RequestEnd::FAILED, SECOND));
    EXPECT_EQ(tracked.failures(FIRST), 0U);
}

// --- The run of consecutive read timeouts (7.3, R-15) ---------------------

TEST(Failure, ARunOfTimeoutsOverEveryLiveUnitLosesTheConnection) {
    // Three units, lost_after_timeouts 4: timeouts of units 1 and 2 alone
    // never lose it, however many; one of unit 3 completes the set.
    FailureTracker tracked({{.unit_id = 1, .rules = rules()},
                            {.unit_id = 2, .rules = rules()},
                            {.unit_id = 3, .rules = rules()}},
                           4);
    tracked.connected(0);
    for (int index = 0; index < 3; ++index) {
        EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
        EXPECT_FALSE(tracked.read_timed_out(SECOND_DEVICE, SECOND).lost);
    }
    EXPECT_EQ(tracked.timeout_run(), 6U);
    EXPECT_TRUE(tracked.read_timed_out(OTHER_UNIT, SECOND).lost);
}

TEST(Failure, AnyValidAnswerEmptiesTheRunAndTheRunNeedsItsLength) {
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules()}, {.unit_id = 2, .rules = rules()}},
        3);
    tracked.connected(0);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_FALSE(tracked.read_timed_out(SECOND_DEVICE, SECOND)
                     .lost);  // both units, 2 < 3
    tracked.answer_seen();
    EXPECT_EQ(tracked.timeout_run(), 0U);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_TRUE(tracked.read_timed_out(SECOND_DEVICE, SECOND).lost);
}

TEST(Failure, OnlyEligibleUnitsAreNeededForTheLoss) {
    // Unit 2 is demoted and unit 3 has no poll group: neither is eligible,
    // so unit 1's timeouts alone lose the connection.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules()},
         {.unit_id = 2, .rules = rules(1)},
         {.unit_id = 3, .rules = rules(), .has_poll_group = false}},
        2);
    tracked.connected(0);
    fail(tracked, SECOND_DEVICE, 1, SECOND);
    ASSERT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_TRUE(tracked.read_timed_out(FIRST, SECOND).lost);
}

TEST(Failure, AReconnectEmptiesTheRunAndAResumeKeepsStatesAndCounts) {
    // demote_after 5: one broken answer and one time-out count 2.
    FailureTracker tracked({{.unit_id = 1, .rules = rules(5)}}, 2);
    tracked.connected(0);
    fail(tracked, FIRST, 1, SECOND);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    tracked.resumed();
    EXPECT_EQ(tracked.timeout_run(), 0U);
    EXPECT_EQ(tracked.failures(FIRST), 2U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    // A reconnect empties the run but keeps the count (PR 137 review, P1).
    tracked.connected(2 * SECOND);
    EXPECT_EQ(tracked.timeout_run(), 0U);
    EXPECT_EQ(tracked.failures(FIRST), 3U);
}

TEST(Failure, WithoutTheRuleATimeoutRunNeverLosesTheConnection) {
    FailureTracker tracked({{.unit_id = 1, .rules = rules()}});
    tracked.connected(0);
    for (int index = 0; index < 10; ++index) {
        EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    }
}

// --- Probes of an all-demoted channel (7.3; D-375) ------------------------

// Two units demoted at once (demote_after 1, lost_after_timeouts `lost`),
// at 1 s: no unit is eligible.
FailureTracker all_demoted(std::uint32_t lost) {
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules(1)}, {.unit_id = 2, .rules = rules(1)}},
        lost);
    tracked.connected(0);
    fail(tracked, FIRST, 1, SECOND);
    fail(tracked, SECOND_DEVICE, 1, SECOND);
    return tracked;
}

TEST(Failure, WithNoUnitEligibleAProbeTimeOutAddsToTheRun) {
    // lost_after_timeouts 3: the third probe time-out loses the connection.
    FailureTracker tracked = all_demoted(3);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    ASSERT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    EXPECT_FALSE(tracked.probe_timed_out(SECOND_DEVICE, 11 * SECOND).lost);
    EXPECT_EQ(tracked.timeout_run(), 2U);
    EXPECT_TRUE(tracked.probe_timed_out(FIRST, 31 * SECOND).lost);
}

TEST(Failure, WithNoUnitEligibleAProbeAnswerEmptiesTheRun) {
    // Two probe time-outs, then a probe answered (a gateway's exception or
    // data, as the engine passes either), then two more: never three in a
    // row (D-375: an answer empties the run when its time-out would add).
    FailureTracker tracked = all_demoted(3);
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    EXPECT_FALSE(tracked.probe_timed_out(SECOND_DEVICE, 11 * SECOND).lost);
    tracked.probe_answer_seen();
    EXPECT_EQ(tracked.timeout_run(), 0U);
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 31 * SECOND).lost);
    EXPECT_FALSE(tracked.probe_timed_out(SECOND_DEVICE, 31 * SECOND).lost);
}

TEST(Failure, WithNoUnitEligibleTimeOutAnswerTimeOutNeverLoses) {
    // lost_after_timeouts 2: a time-out, a probe answered, a time-out.
    FailureTracker tracked = all_demoted(2);
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    tracked.probe_answer_seen();
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 31 * SECOND).lost);
    EXPECT_EQ(tracked.timeout_run(), 1U);
}

TEST(Failure, WithAnEligibleUnitAProbeAnswerLeavesTheRun) {
    // R10 stands while a unit is eligible: unit 2's read time-outs build
    // the run, and an answer to unit 1's probe neither empties it nor adds.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules(1)}, {.unit_id = 2, .rules = rules(9)}},
        5);
    tracked.connected(0);
    fail(tracked, FIRST, 1, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_FALSE(tracked.read_timed_out(SECOND_DEVICE, 2 * SECOND).lost);
    EXPECT_FALSE(tracked.read_timed_out(SECOND_DEVICE, 2 * SECOND).lost);
    tracked.probe_answer_seen();
    EXPECT_EQ(tracked.timeout_run(), 2U);
}

TEST(Failure, WithAnEligibleUnitAProbeTimeOutAddsNothing) {
    // D-140 unchanged: unit 2 is still polled, so unit 1's probes add
    // nothing to the run however many time out.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules(1)}, {.unit_id = 2, .rules = rules()}},
        2);
    tracked.connected(0);
    fail(tracked, FIRST, 1, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    for (int index = 0; index < 5; ++index) {
        EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    }
    EXPECT_EQ(tracked.timeout_run(), 0U);
}

TEST(Failure, WithoutTheRuleAProbeTimeOutNeverLosesTheConnection) {
    FailureTracker tracked = all_demoted(0);
    for (int index = 0; index < 10; ++index) {
        EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    }
    EXPECT_EQ(tracked.timeout_run(), 0U);
}

TEST(Failure, AProbeTimeOutThatLosesTheConnectionKeepsTheBackOff) {
    // As D-139 for a read: the probe that loses the connection is not a
    // failed probe, so the back-off is not doubled. The one before it
    // doubles it (10 s to 20 s from 11 s: due at 31 s).
    FailureTracker tracked = all_demoted(2);
    EXPECT_FALSE(tracked.probe_timed_out(FIRST, 11 * SECOND).lost);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 31 * SECOND);
    EXPECT_TRUE(tracked.probe_timed_out(SECOND_DEVICE, 11 * SECOND).lost);
    EXPECT_EQ(tracked.probe_due_ns(SECOND_DEVICE), 11 * SECOND);
}

// --- The lead's ruling on 7.3 (D-139) -------------------------------------

TEST(Failure, TheTimeOutThatLosesTheConnectionIsNotCountedTowardDemotion) {
    // One unit, lost_after_timeouts 3, demote_after 3. Three time-outs: the
    // third loses the connection, and the device keeps 2 failures. After
    // the reconnect, which keeps states and counts (a close the driver made
    // itself, resumed), the run is empty: the next time-out makes 3 and
    // demotes it, with the run at 1.
    FailureTracker tracked({{.unit_id = 1, .rules = rules()}}, 3);
    tracked.connected(0);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    const FailureTracker::TimeoutEnd third =
        tracked.read_timed_out(FIRST, SECOND);
    EXPECT_TRUE(third.lost);
    EXPECT_FALSE(third.demoted);
    EXPECT_EQ(tracked.failures(FIRST), 2U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    tracked.resumed();
    const FailureTracker::TimeoutEnd fourth =
        tracked.read_timed_out(FIRST, 2 * SECOND);
    EXPECT_FALSE(fourth.lost);
    EXPECT_TRUE(fourth.demoted);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.timeout_run(), 1U);
}

TEST(Failure, ADeadUnitAmongLiveOnesIsDemotedWithoutLosingTheConnection) {
    // Two units, lost_after_timeouts 3, demote_after 3: unit 1 is dead,
    // unit 2 answers between. The run never spans both units, so the
    // connection stays, and unit 1 is demoted at its third time-out.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules()}, {.unit_id = 2, .rules = rules()}},
        3);
    tracked.connected(0);
    for (int index = 0; index < 2; ++index) {
        EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
        (void)tracked.request_ended(SECOND_DEVICE, RequestEnd::ANSWERED,
                                    SECOND);
        tracked.answer_seen();
    }
    const FailureTracker::TimeoutEnd third =
        tracked.read_timed_out(FIRST, SECOND);
    EXPECT_FALSE(third.lost);
    EXPECT_TRUE(third.demoted);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::RUNNING);
}

TEST(Failure, WithNoEligibleUnitTheRunsLengthAloneDecides) {
    // D-139: both devices without a poll group (keep-alive only): neither is
    // eligible, and two time-outs lose the connection.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules(), .has_poll_group = false},
         {.unit_id = 2, .rules = rules(), .has_poll_group = false}},
        2);
    tracked.connected(0);
    EXPECT_FALSE(tracked.read_timed_out(FIRST, SECOND).lost);
    EXPECT_TRUE(tracked.read_timed_out(FIRST, SECOND).lost);
}

// --- PR 137 review: a reconnect keeps demotion; one probe per unit --------

TEST(Failure, AReconnectKeepsDemotionAndCounts) {
    // Q2: a demoted device stays demoted across a lost connection, with its
    // probe schedule; another device's count is kept.
    FailureTracker tracked(
        {{.unit_id = 1, .rules = rules(1)}, {.unit_id = 2, .rules = rules()}});
    tracked.connected(0);
    fail(tracked, FIRST, 1, SECOND);
    fail(tracked, SECOND_DEVICE, 2, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    tracked.lost();
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::CONNECTING);
    tracked.connected(2 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 11 * SECOND);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.failures(SECOND_DEVICE), 2U);
}

TEST(Failure, OneProbeServesEveryDeviceOfAUnit) {
    // Q5: two slices of one unit are demoted together; the first probes for
    // both, and its answer recovers both.
    FailureTracker tracked = tracker(
        {{.unit_id = 7, .rules = rules(1)}, {.unit_id = 7, .rules = rules(1)}});
    fail(tracked, FIRST, 1, SECOND);
    ASSERT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
    EXPECT_TRUE(tracked.probes_for_unit(FIRST));
    EXPECT_FALSE(tracked.probes_for_unit(SECOND_DEVICE));
    tracked.probe_ended(FIRST, false, 11 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(SECOND_DEVICE), 31 * SECOND);
    tracked.probe_ended(FIRST, true, 31 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::INITIALISING);
}

TEST(FailureTracker, AUnitThatAnswersOnlyProbesBacksOffFurtherEachTime) {
    // G6: demote_after 1, back-off 1 s to 8 s. The probe answers, the next
    // poll fails: demoted again with the back-off doubled, 2 s, then 4 s,
    // 8 s, 8 s. A poll that answers resets it to 1 s.
    FailureRules rules;
    rules.demote_after = 1;
    rules.backoff_ns = SECOND;
    rules.backoff_max_ns = 8 * SECOND;
    FailureTracker tracker({{.unit_id = 1, .rules = rules}});
    tracker.connected(0);
    std::int64_t now = 0;
    (void)tracker.request_ended(0, RequestEnd::FAILED, now);
    EXPECT_EQ(tracker.probe_due_ns(0), now + SECOND);
    // A probe answers, the next poll fails: the wait until the next probe.
    const auto flap = [&] {
        now = tracker.probe_due_ns(0);
        tracker.probe_ended(0, true, now);
        (void)tracker.request_ended(0, RequestEnd::FAILED, now);
        return tracker.probe_due_ns(0) - now;
    };
    const std::vector<std::int64_t> waits{flap(), flap(), flap(), flap()};
    EXPECT_EQ(waits, (std::vector<std::int64_t>{2 * SECOND, 4 * SECOND,
                                                8 * SECOND, 8 * SECOND}));
    EXPECT_EQ(tracker.state(0), DeviceStatus::DEMOTED);
    now = tracker.probe_due_ns(0);
    tracker.probe_ended(0, true, now);
    (void)tracker.request_ended(0, RequestEnd::ANSWERED, now);
    (void)tracker.request_ended(0, RequestEnd::FAILED, now);
    EXPECT_EQ(tracker.probe_due_ns(0), now + SECOND);
}

// --- The identity check (D-147; DI 3.6, 7.3) ------------------------------

// A device with identity checks: its check may take 4 s; its channel's
// longest group period is 10 s.
FailureTracker::Device identified(std::uint32_t unit_id,
                                  std::int64_t grace_ns = 0) {
    return {.unit_id = unit_id,
            .rules = rules(3, grace_ns),
            .identify = true,
            .identity_wait_ns = 4 * SECOND,
            .full_period_ns = 10 * SECOND};
}

TEST(Failure, AConnectOrARecoveryStartsTheCheckAndResumingDoesNot) {
    FailureTracker tracked =
        tracker({identified(1), {.unit_id = 2, .rules = rules()}});
    EXPECT_TRUE(tracked.identity_pending(FIRST));
    EXPECT_FALSE(tracked.identity_pending(SECOND_DEVICE));  // no checks
    tracked.identity_passed(FIRST);
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    // The driver's own close and reconnect within connect_timeout: no check.
    tracked.resumed();
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    // A lost connection and a connect: checked again.
    tracked.lost();
    tracked.connected(SECOND);
    EXPECT_TRUE(tracked.identity_pending(FIRST));
    tracked.identity_passed(FIRST);
    // Demoted, then recovered by a probe: checked again; a demoted device
    // is not checked at a connect, only when a probe recovers it.
    fail(tracked, FIRST, 3, 2 * SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    tracked.lost();
    tracked.connected(3 * SECOND);
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    tracked.probe_ended(FIRST, true, 13 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.identity_pending(FIRST));
}

TEST(Failure, AnIdentityReadCountsTowardDemotionButNotTheRun) {
    FailureTracker tracked(
        {identified(1, 5 * SECOND), {.unit_id = 2, .rules = rules()}}, 2);
    tracked.connected(0);
    // Within the grace: not counted.
    EXPECT_FALSE(tracked.identity_ended(FIRST, RequestEnd::FAILED, SECOND));
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    // Outside it: counted, and demoted as a polled read would be, never
    // MISMATCH; the run of time-outs is untouched.
    (void)tracked.read_timed_out(SECOND_DEVICE, 5 * SECOND);
    ASSERT_EQ(tracked.timeout_run(), 1U);
    EXPECT_FALSE(tracked.identity_ended(FIRST, RequestEnd::FAILED, 6 * SECOND));
    EXPECT_FALSE(tracked.identity_ended(FIRST, RequestEnd::FAILED, 6 * SECOND));
    EXPECT_TRUE(tracked.identity_ended(FIRST, RequestEnd::FAILED, 6 * SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_EQ(tracked.timeout_run(), 1U);
}

TEST(Failure, AnAnsweredIdentityReadIsNoRecovery) {
    FailureTracker tracked = tracker({identified(1)});
    fail(tracked, FIRST, 2, SECOND);
    // It empties the count, but makes the device no RUNNING and leaves the
    // back-off as it grew.
    EXPECT_FALSE(tracked.identity_ended(FIRST, RequestEnd::ANSWERED, SECOND));
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    // Busy: neither way.
    fail(tracked, FIRST, 1, SECOND);
    (void)tracked.identity_ended(FIRST, RequestEnd::NOT_COUNTED, SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
}

TEST(Failure, AUnitThatAnswersOnlyItsIdentityBacksOffToTheMaximum) {
    // Probe answered, identity answered and matched, every poll failed:
    // the back-off grows as for a unit that answers only probes (G6).
    FailureTracker tracked = tracker({identified(1)});
    fail(tracked, FIRST, 3, 0);
    std::int64_t now = 0;
    std::vector<std::int64_t> waits;
    for (int round = 0; round < 4; ++round) {
        ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
        waits.push_back(tracked.probe_due_ns(FIRST) - now);
        now = tracked.probe_due_ns(FIRST);
        tracked.probe_ended(FIRST, true, now);
        ASSERT_TRUE(tracked.identity_pending(FIRST));
        (void)tracked.identity_ended(FIRST, RequestEnd::ANSWERED, now);
        tracked.identity_passed(FIRST);
        fail(tracked, FIRST, 3, now);
    }
    EXPECT_EQ(waits, (std::vector<std::int64_t>{10 * SECOND, 20 * SECOND,
                                                35 * SECOND, 35 * SECOND}));
}

TEST(Failure, AMismatchIsLeftThroughInitialisingAndRecheckedAtConstantBackoff) {
    FailureTracker tracked = tracker({identified(1)});
    tracked.identity_mismatched(FIRST, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::MISMATCH);
    EXPECT_FALSE(tracked.polled(FIRST));
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 11 * SECOND);
    // A failed re-check counts; a mismatch again keeps the back-off as it is.
    (void)tracked.identity_ended(FIRST, RequestEnd::FAILED, 11 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::MISMATCH);
    // A poll's end is not counted for it: it is not polled.
    fail(tracked, FIRST, 1, 11 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
    tracked.identity_passed(FIRST);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    tracked.identity_mismatched(FIRST, 12 * SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 22 * SECOND);
    // A match makes it INITIALISING; only a poll's answer makes it RUNNING.
    tracked.identity_passed(FIRST);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 23 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
    // A mismatch only from INITIALISING.
    tracked.identity_mismatched(FIRST, 24 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
}

TEST(Failure, ADeadMismatchedDeviceIsDemoted) {
    FailureTracker tracked = tracker({identified(1)});
    tracked.identity_mismatched(FIRST, 0);
    (void)tracked.identity_ended(FIRST, RequestEnd::FAILED, SECOND);
    (void)tracked.identity_ended(FIRST, RequestEnd::FAILED, SECOND);
    EXPECT_TRUE(tracked.identity_ended(FIRST, RequestEnd::FAILED, SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
}

// Three devices, the first two on one unit, each matched and RUNNING.
FailureTracker running_three() {
    FailureTracker tracked =
        tracker({identified(1, 5 * SECOND), identified(1, 5 * SECOND),
                 identified(2, 5 * SECOND)});
    for (std::uint32_t device = 0; device < 3; ++device) {
        tracked.identity_passed(device);
        (void)tracked.request_ended(device, RequestEnd::ANSWERED, 6 * SECOND);
    }
    return tracked;
}

TEST(Failure, ARestartChecksEveryRunningDeviceOfTheUnitAgain) {
    FailureTracker tracked = running_three();
    const std::uint64_t first = tracked.epoch(FIRST);
    const std::uint64_t second = tracked.epoch(SECOND_DEVICE);
    const std::uint64_t other = tracked.epoch(OTHER_UNIT);
    tracked.restarted(FIRST, 10 * SECOND);
    // The restart's epoch (D-181, the committee's SHOULD 6 on PR 214): an
    // order check 8 passed before it is refused at execution.
    EXPECT_EQ(tracked.epoch(FIRST), first + 1);
    EXPECT_EQ(tracked.epoch(SECOND_DEVICE), second + 1);
    EXPECT_EQ(tracked.epoch(OTHER_UNIT), other);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.identity_pending(FIRST));
    EXPECT_EQ(tracked.identity_since_ns(FIRST), 10 * SECOND);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.identity_pending(SECOND_DEVICE));
    EXPECT_EQ(tracked.state(OTHER_UNIT), DeviceStatus::RUNNING);
    // The grace started again: no failure counted within it.
    fail(tracked, FIRST, 3, 14 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
}

TEST(Failure, ARestartWhileInitialisingChangesNothing) {
    FailureTracker tracked = running_three();
    tracked.restarted(FIRST, 10 * SECOND);
    tracked.identity_passed(FIRST);
    tracked.restarted(FIRST, 15 * SECOND);
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
}

TEST(Failure, ARestartReArmsTheGraceOnceUntilAFullPeriodPasses) {
    // The grace is 5 s, the longest group 10 s (ruling item 6).
    FailureTracker tracked = running_three();
    tracked.restarted(FIRST, 10 * SECOND);  // re-armed: until 15 s
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 16 * SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
    // Again 6 s later, within the 10 s: not re-armed, failures count.
    tracked.restarted(FIRST, 16 * SECOND);
    fail(tracked, FIRST, 1, 17 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
    // A full period without a restart: re-armed again.
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 27 * SECOND);
    tracked.restarted(FIRST, 27 * SECOND);
    fail(tracked, FIRST, 1, 28 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
}

TEST(Failure, ARestartWhileInitialisingStillCountsForTheReArm) {
    // Review D8: the bound on a restart storm. A restart seen while the
    // device is INITIALISING changes no state but starts the full period
    // again, so a third restart 4 s after it re-arms nothing.
    FailureTracker tracked = running_three();
    tracked.restarted(FIRST, 10 * SECOND);  // re-armed: until 15 s
    tracked.restarted(FIRST, 18 * SECOND);  // while INITIALISING
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 19 * SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
    tracked.restarted(FIRST, 22 * SECOND);  // 12 s after the first
    fail(tracked, FIRST, 1, 23 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
}

TEST(Failure, AnAnsweredIdentityReadLeavesTheRunOfTimeOuts) {
    // Review F4: an identity read neither adds to the run nor empties it
    // (DI 7.3), even when it is answered.
    FailureTracker tracked({identified(1), {.unit_id = 2, .rules = rules()}},
                           3);
    tracked.connected(0);
    (void)tracked.read_timed_out(SECOND_DEVICE, SECOND);
    ASSERT_EQ(tracked.timeout_run(), 1U);
    EXPECT_FALSE(
        tracked.identity_ended(FIRST, RequestEnd::ANSWERED, 2 * SECOND));
    EXPECT_EQ(tracked.timeout_run(), 1U);
}

TEST(Failure, UnsetBoundsNeverMismatchByTheClockAndReArmOnce) {
    // Review of PR 171: a device given no deadline and no full period.
    FailureTracker::Device device = identified(1, 5 * SECOND);
    device.identity_wait_ns = FailureTracker::Device{}.identity_wait_ns;
    device.full_period_ns = FailureTracker::Device{}.full_period_ns;
    FailureTracker tracked = tracker({device});
    EXPECT_EQ(tracked.identity_deadline_ns(FIRST), NEVER_NS);
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 6 * SECOND);
    tracked.restarted(FIRST, 100 * SECOND);  // the first: re-armed
    fail(tracked, FIRST, 1, 101 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 0U);
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 200 * SECOND);
    tracked.restarted(FIRST, 1'000 * SECOND);  // never again
    fail(tracked, FIRST, 1, 1'001 * SECOND);
    EXPECT_EQ(tracked.failures(FIRST), 1U);
}

TEST(Failure, APendingCheckHasItsDeadline) {
    // Pending from the connect, until 4 s later (ruling item 2).
    FailureTracker tracked(std::vector<FailureTracker::Device>{identified(1)});
    tracked.connected(3 * SECOND);
    EXPECT_EQ(tracked.identity_since_ns(FIRST), 3 * SECOND);
    EXPECT_EQ(tracked.identity_deadline_ns(FIRST), 7 * SECOND);
}

TEST(Failure, AnAnsweredPollMakesNoDeviceRunningBeforeItsCheck) {
    // Review M4: while the check is pending the device stays INITIALISING.
    FailureTracker tracked = tracker({identified(1)});
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    tracked.identity_passed(FIRST);
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
}

TEST(Failure, AFailedReCheckIsDueAgainAtTheConstantBackoff) {
    // Review M5: 1 s, then 11 s, then 21 s; the re-check's own deadline
    // runs from its due time.
    FailureTracker tracked = tracker({identified(1)});
    tracked.identity_mismatched(FIRST, SECOND);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 11 * SECOND);
    tracked.identity_mismatched(FIRST, 11 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::MISMATCH);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 21 * SECOND);
    EXPECT_EQ(tracked.identity_deadline_ns(FIRST), 25 * SECOND);
}

TEST(Failure, ResumingKeepsAMismatch) {
    FailureTracker tracked = tracker({identified(1)});
    tracked.identity_mismatched(FIRST, SECOND);
    tracked.resumed();
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::MISMATCH);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 11 * SECOND);
}

TEST(Failure, ADeviceWithItsCheckPendingIsNotEligibleForTheRun) {
    // Review S8: its identity reads add nothing to the run, so its unit
    // never joins it; a dead connection still closes on the other units'.
    FailureTracker tracked({identified(1), {.unit_id = 2, .rules = rules(9)}},
                           2);
    tracked.connected(0);
    ASSERT_TRUE(tracked.identity_pending(FIRST));
    EXPECT_FALSE(tracked.read_timed_out(SECOND_DEVICE, SECOND).lost);
    EXPECT_TRUE(tracked.read_timed_out(SECOND_DEVICE, SECOND).lost);
}

// --- REFUSING (3.5, 7.4; DI 0.19, the owner's ruling on #364, D-278) ----

// A device with a full poll period of 2 s, as the engine gives it, and
// `grace_ns` of startup_grace.
FailureTracker::Device refusing_device(std::int64_t grace_ns = 0) {
    return {.unit_id = 1,
            .rules = rules(3, grace_ns),
            .full_period_ns = 2 * SECOND};
}

TEST(Refusing, AFullPeriodOfRefusalsMakesTheDeviceRefusing) {
    FailureTracker tracked = tracker({refusing_device()});
    EXPECT_FALSE(tracked.refused_service(FIRST, SECOND));
    EXPECT_FALSE(tracked.refused_service(FIRST, 2 * SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.refused_service(FIRST, 3 * SECOND));  // 2 s since
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
    EXPECT_FALSE(tracked.polled(FIRST));
    EXPECT_TRUE(tracked.probes_for_unit(FIRST));
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 13 * SECOND);  // `backoff` 10 s
    EXPECT_EQ(tracked.failures(FIRST), 0U);
}

TEST(Refusing, AnyOtherEndOfARequestStartsThePeriodAgain) {
    // "Every request of a full poll period": an answer that is not a
    // refusal, or a failure, ends the run.
    for (const RequestEnd end : {RequestEnd::ANSWERED, RequestEnd::FAILED}) {
        FailureTracker tracked = tracker({refusing_device()});
        (void)tracked.refused_service(FIRST, SECOND);
        (void)tracked.request_ended(FIRST, end, 2 * SECOND);
        EXPECT_FALSE(tracked.refused_service(FIRST, 3 * SECOND));
        EXPECT_FALSE(tracked.refused_service(FIRST, 4 * SECOND));
        EXPECT_NE(tracked.state(FIRST), DeviceStatus::REFUSING);
        EXPECT_TRUE(tracked.refused_service(FIRST, 5 * SECOND));
    }
}

TEST(Refusing, BusyLeavesThePeriodRunning) {
    FailureTracker busy = tracker({refusing_device()});
    (void)busy.refused_service(FIRST, SECOND);
    (void)busy.request_ended(FIRST, RequestEnd::NOT_COUNTED, 2 * SECOND);
    EXPECT_TRUE(busy.refused_service(FIRST, 3 * SECOND));
}

TEST(Refusing, RefusalsWithinTheGraceDoNotStartThePeriod) {
    FailureTracker tracked = tracker({refusing_device(5 * SECOND)});
    EXPECT_FALSE(tracked.refused_service(FIRST, SECOND));
    EXPECT_FALSE(tracked.refused_service(FIRST, 4 * SECOND));
    EXPECT_FALSE(tracked.refused_service(FIRST, 5 * SECOND));  // starts here
    EXPECT_FALSE(tracked.refused_service(FIRST, 6 * SECOND));
    EXPECT_TRUE(tracked.refused_service(FIRST, 7 * SECOND));
}

TEST(Refusing, AProbeThatIsNotARefusalRecoversThroughInitialising) {
    FailureTracker tracked = tracker({refusing_device()});
    (void)tracked.refused_service(FIRST, SECOND);
    ASSERT_TRUE(tracked.refused_service(FIRST, 3 * SECOND));
    const std::uint64_t epoch = tracked.epoch(FIRST);
    tracked.probe_ended(FIRST, true, 13 * SECOND, true);  // refused again
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 33 * SECOND);  // doubled to 20 s
    tracked.probe_ended(FIRST, false, 33 * SECOND);       // no answer
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
    EXPECT_EQ(tracked.probe_due_ns(FIRST), 68 * SECOND);  // 35 s, the max
    EXPECT_EQ(tracked.epoch(FIRST), epoch);
    tracked.probe_ended(FIRST, true, 68 * SECOND);  // a valid answer
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.polled(FIRST));
    // RUNNING by a poll that answers, never straight from REFUSING.
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 69 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::RUNNING);
    // A full period of refusals after that makes it REFUSING again.
    (void)tracked.refused_service(FIRST, 70 * SECOND);
    EXPECT_TRUE(tracked.refused_service(FIRST, 72 * SECOND));
}

TEST(Refusing, ARecoveredDeviceWithIdentityChecksItFirst) {
    FailureTracker::Device device = refusing_device();
    device.identify = true;
    FailureTracker tracked = tracker({device});
    tracked.identity_passed(FIRST);
    (void)tracked.refused_service(FIRST, SECOND);
    ASSERT_TRUE(tracked.refused_service(FIRST, 3 * SECOND));
    EXPECT_FALSE(tracked.identity_pending(FIRST));
    tracked.probe_ended(FIRST, true, 13 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.identity_pending(FIRST));
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 14 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);  // M4
}

TEST(Refusing, ARefusalOnTheIdentityReadKeepsTheCheckPending) {
    // "Identity not yet read" (the owner's ruling): no RUNNING, no
    // MISMATCH; a full period of them makes the device REFUSING.
    FailureTracker::Device device = refusing_device();
    device.identify = true;
    FailureTracker tracked = tracker({device});
    EXPECT_FALSE(tracked.refused_service(FIRST, SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.identity_pending(FIRST));
    EXPECT_TRUE(tracked.refused_service(FIRST, 3 * SECOND));
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
}

TEST(Refusing, ADemotedDeviceWhoseProbeIsRefusedIsInitialising) {
    // The owner's ruling on #364: a refusal is an answer, so the probe
    // recovers the device to INITIALISING; the full-period rule decides
    // afterwards.
    FailureTracker tracked = tracker({refusing_device()});
    fail(tracked, FIRST, 3, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    tracked.probe_ended(FIRST, true, 11 * SECOND, true);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    (void)tracked.refused_service(FIRST, 12 * SECOND);
    EXPECT_TRUE(tracked.refused_service(FIRST, 14 * SECOND));
}

TEST(Refusing, ARecoveryByARefusedProbeIsNotServedUntilAnAnswer) {
    // 11.3, D-278: the engine logs "recovered" only once served.
    FailureTracker::Device device = refusing_device();
    device.rules.demote_after = 1;
    FailureTracker tracked = tracker({device});
    EXPECT_TRUE(tracked.served(FIRST));
    (void)tracked.request_ended(FIRST, RequestEnd::FAILED, 5 * SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    tracked.probe_ended(FIRST, true, 20 * SECOND, true);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_FALSE(tracked.served(FIRST));
    (void)tracked.refused_service(FIRST, 21 * SECOND);
    EXPECT_FALSE(tracked.served(FIRST));
    (void)tracked.request_ended(FIRST, RequestEnd::ANSWERED, 22 * SECOND);
    EXPECT_TRUE(tracked.served(FIRST));
}

TEST(Refusing, RefusingIsKeptAcrossALostConnection) {
    FailureTracker tracked = tracker({refusing_device()});
    (void)tracked.refused_service(FIRST, SECOND);
    ASSERT_TRUE(tracked.refused_service(FIRST, 3 * SECOND));
    tracked.lost();
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::CONNECTING);
    tracked.connected(4 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
    EXPECT_TRUE(tracked.probes_for_unit(FIRST));
}

TEST(Refusing, NoFullPeriodNeverRefusing) {
    // A device without a full poll period (no poll group) never becomes
    // REFUSING by its period.
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules(), .has_poll_group = false}});
    for (std::int64_t at = 1; at <= 100; ++at) {
        EXPECT_FALSE(tracked.refused_service(FIRST, at * SECOND));
    }
    EXPECT_NE(tracked.state(FIRST), DeviceStatus::REFUSING);
}

// --- D-366: a device no request can probe without a side effect -----------

TEST(Failure, ADeviceThatIsNotProbeableIsNeverProbed) {
    // Demoted, it is not the probing device of its unit, and its demotion
    // stands until a connect.
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules(1), .probeable = false}});
    fail(tracked, FIRST, 1, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    EXPECT_FALSE(tracked.probes_for_unit(FIRST));
}

TEST(Failure, AnotherDeviceOfTheUnitProbesForIt) {
    // Two devices of one unit, the first not probeable: the second probes
    // for the unit, and its answer recovers both (Q5).
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules(1), .probeable = false},
                 {.unit_id = 1, .rules = rules(1)}});
    fail(tracked, FIRST, 1, SECOND);
    fail(tracked, SECOND_DEVICE, 1, SECOND);
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    ASSERT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
    EXPECT_FALSE(tracked.probes_for_unit(FIRST));
    EXPECT_TRUE(tracked.probes_for_unit(SECOND_DEVICE));
    tracked.probe_ended(SECOND_DEVICE, true, 20 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::INITIALISING);
}

TEST(Failure, AConnectEndsTheDemotionOfADeviceThatIsNotProbeable) {
    // A connect after a loss makes it INITIALISING, to be polled again; a
    // close the driver made itself and resumed within `connect_timeout`
    // (R-17) keeps it DEMOTED, and a probeable device stays DEMOTED across
    // a connect as before (7.3).
    FailureTracker tracked =
        tracker({{.unit_id = 1, .rules = rules(1), .probeable = false},
                 {.unit_id = OTHER_UNIT, .rules = rules(1)}});
    fail(tracked, FIRST, 1, SECOND);
    fail(tracked, SECOND_DEVICE, 1, SECOND);
    tracked.resumed();
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::DEMOTED);
    tracked.lost();
    tracked.connected(2 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
    EXPECT_TRUE(tracked.polled(FIRST));
    EXPECT_EQ(tracked.state(SECOND_DEVICE), DeviceStatus::DEMOTED);
}

TEST(Failure, AConnectEndsTheRefusalOfADeviceThatIsNotProbeable) {
    // REFUSING, kept across a connect as a demotion is (D-278), unless no
    // probe would ever end it.
    FailureTracker tracked = tracker({{.unit_id = 1,
                                       .rules = rules(1),
                                       .probeable = false,
                                       .full_period_ns = SECOND}});
    ASSERT_FALSE(tracked.refused_service(FIRST, SECOND));
    ASSERT_TRUE(tracked.refused_service(FIRST, 2 * SECOND));
    ASSERT_EQ(tracked.state(FIRST), DeviceStatus::REFUSING);
    EXPECT_FALSE(tracked.probes_for_unit(FIRST));
    tracked.lost();
    tracked.connected(3 * SECOND);
    EXPECT_EQ(tracked.state(FIRST), DeviceStatus::INITIALISING);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
