// The fail-safe state machine of local outputs (driver interface contract
// 8.13.2 to 8.13.4; #287 slice 287-c; D-253), stepped with an injected
// clock: control lost and its grace, `after` and ends; the states and
// their repeats; precedence; the journal; the reading of rule 2.

#include "fail_safe.h"

#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::ControlRead;
using detail::FailSafeCondition;
using detail::FailSafeEvent;
using detail::FailSafeInput;
using detail::FailSafeRecord;
using detail::FailSafeState;
using detail::FailSafeTable;
using detail::FailSafeWrite;
using detail::RefusalHandover;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t SECOND_NS = 1'000'000'000;
constexpr std::int64_t GRACE_NS = 60 * SECOND_NS;
constexpr std::int64_t RETRY_NS = 5 * SECOND_NS;
constexpr std::uint64_t SAFE_PATTERN = 0;
constexpr std::uint64_t RELEASE_PATTERN = 7;

TagReading mode_reading(std::int64_t mode, std::uint8_t quality,
                        std::uint16_t flags) {
    TagReading reading{};
    reading.code = SCADA_OK;
    reading.value.type = SCADA_TYPE_INT64;
    reading.value.quality = quality;
    reading.value.quality_flags = flags;
    reading.value.value = std::bit_cast<std::uint64_t>(mode);
    return reading;
}

TagReading auto_mode() {
    return mode_reading(static_cast<std::int64_t>(OutputMode::AUTO),
                        SCADA_QUALITY_GOOD, 0);
}

FailSafeInput input(ControlRead control, TagReading mode = auto_mode(),
                    bool usable = true) {
    return FailSafeInput{
        .mode = mode, .control = control, .device_usable = usable};
}

CompiledOutput make_output() {
    CompiledOutput output;
    output.name = "pump";
    output.kind = OutputKind::SINGLE;
    output.fail_safe.on_shutdown = FailSafeAction::SAFE;
    output.fail_safe.on_control_loss = FailSafeAction::SAFE;
    output.fail_safe.on_generation_change = FailSafeAction::HOLD;
    output.fail_safe.control_loss_after_ns = 0;
    output.fail_safe.retry_ns = RETRY_NS;
    output.fail_safe.max_refusals = 3;
    output.fail_safe.safe = OrderChoice{
        .list = OrderList::VALUE, .pattern = SAFE_PATTERN, .width = 1};
    output.fail_safe.release = OrderChoice{
        .list = OrderList::VALUE, .pattern = RELEASE_PATTERN, .width = 1};
    return output;
}

// One output, attached at 0, with the grace of 60 s.
// NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test rig whose parts are its interface
struct Rig {
    explicit Rig(CompiledOutput made = make_output(), std::size_t journal = 64,
                 std::int64_t attach_ns = 0)
        : output(std::move(made)),
          pointers{&output},
          table(pointers, GRACE_NS, attach_ns, journal) {}

    // One cycle at `now`: evaluate, then the write if one is due.
    bool step(std::int64_t now, const FailSafeInput& read) {
        table.evaluate(0, now, read);
        return table.due(0, now, write);
    }

    [[nodiscard]] FailSafeState state() const { return table.state(0); }

    std::vector<FailSafeRecord> records() {
        std::vector<FailSafeRecord> out;
        FailSafeRecord record{};
        while (table.take_record(record)) {
            out.push_back(record);
        }
        return out;
    }

    CompiledOutput output;
    std::array<const CompiledOutput*, 1> pointers;
    FailSafeTable table;
    FailSafeWrite write{};
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// A rig whose grace ended with an UP read at 1 s.
Rig& seen_up(Rig& rig) {
    rig.step(SECOND_NS, input(ControlRead::UP));
    return rig;
}

// --- Rule 1 -----------------------------------------------------------------

TEST(FailSafeMode, AutoIsGoodAutoOrOwnerDownWithAStoredAuto) {
    const auto automatic = static_cast<std::int64_t>(OutputMode::AUTO);
    EXPECT_TRUE(mode_reads_auto(auto_mode()));
    EXPECT_TRUE(mode_reads_auto(
        mode_reading(automatic, SCADA_QUALITY_GOOD, SCADA_FLAG_LOCAL_TIME)));
    EXPECT_TRUE(mode_reads_auto(
        mode_reading(automatic, SCADA_QUALITY_BAD, SCADA_FLAG_OWNER_DOWN)));
    EXPECT_FALSE(mode_reads_auto(
        mode_reading(automatic, SCADA_QUALITY_BAD,
                     SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_COMM_FAIL)));
    EXPECT_FALSE(mode_reads_auto(mode_reading(
        static_cast<std::int64_t>(OutputMode::MANUAL), SCADA_QUALITY_GOOD, 0)));
    EXPECT_FALSE(
        mode_reads_auto(mode_reading(automatic, SCADA_QUALITY_UNCERTAIN, 0)));
    // A mode tag that cannot be read (`scada-cmd`'s region refused, rule
    // 1's gap on #308) is not AUTO.
    EXPECT_FALSE(mode_reads_auto(TagReading{}));
}

// --- Rule 2 -----------------------------------------------------------------

TEST(FailSafeControl, UpOnlyFromALiveStatusThatIsNotDown) {
    scada_proc_status_t status{};
    status.down = 0;
    EXPECT_EQ(detail::judge_control(SCADA_OK, status, false), ControlRead::UP);
    EXPECT_EQ(detail::judge_control(SCADA_OK, status, true), ControlRead::UP);
    status.down = 1;
    EXPECT_EQ(detail::judge_control(SCADA_OK, status, false),
              ControlRead::DOWN);
    EXPECT_EQ(detail::judge_control(SCADA_OK, status, true),
              ControlRead::NOT_KNOWN);
    // A call that failed is never UP, whatever `down` says.
    status.down = 0;
    EXPECT_EQ(detail::judge_control(SCADA_E_INVALID, status, false),
              ControlRead::DOWN);
}

TEST(FailSafeControl, AStaleOrAbsentHandOverIsNotARefusal) {
    RefusalHandover handover;
    EXPECT_FALSE(handover.refused_fresh(SECOND_NS, detail::REFUSAL_MAX_AGE_NS));
    handover.publish(10 * SECOND_NS, true);
    EXPECT_TRUE(
        handover.refused_fresh(10 * SECOND_NS, detail::REFUSAL_MAX_AGE_NS));
    EXPECT_TRUE(
        handover.refused_fresh(10 * SECOND_NS + detail::REFUSAL_MAX_AGE_NS,
                               detail::REFUSAL_MAX_AGE_NS));
    EXPECT_FALSE(
        handover.refused_fresh(10 * SECOND_NS + detail::REFUSAL_MAX_AGE_NS + 1,
                               detail::REFUSAL_MAX_AGE_NS));
    handover.publish(20 * SECOND_NS, false);
    EXPECT_FALSE(
        handover.refused_fresh(20 * SECOND_NS, detail::REFUSAL_MAX_AGE_NS));
}

TEST(FailSafeControl, TheRefusalFeedAndTheControlRead) {
    RefusalHandover handover;
    const scada_proc_status_t running{};
    scada_proc_status_t down{};
    down.down = 1;
    scada_map_status refused{};
    refused.refused_now = 1;
    // A running control is up whatever the feed says.
    feed_refusal(handover, SCADA_OK, refused, 10 * SECOND_NS);
    EXPECT_EQ(detail::read_control(SCADA_OK, running, handover, 10 * SECOND_NS),
              ControlRead::UP);
    // Down with a fresh refusal: NOT_KNOWN, until the look is too old.
    EXPECT_EQ(detail::read_control(SCADA_OK, down, handover, 11 * SECOND_NS),
              ControlRead::NOT_KNOWN);
    EXPECT_EQ(
        detail::read_control(SCADA_OK, down, handover,
                             10 * SECOND_NS + detail::REFUSAL_MAX_AGE_NS + 1),
        ControlRead::DOWN);
    // A call that failed, or a status that answered an error, is DOWN.
    EXPECT_EQ(detail::read_control(SCADA_E_INVALID, running, handover,
                                   11 * SECOND_NS),
              ControlRead::NOT_KNOWN);
    // A look that found no refusal, and a map-status call that failed,
    // publish none.
    feed_refusal(handover, SCADA_OK, scada_map_status{}, 12 * SECOND_NS);
    EXPECT_EQ(detail::read_control(SCADA_OK, down, handover, 12 * SECOND_NS),
              ControlRead::DOWN);
    feed_refusal(handover, SCADA_E_INVALID, refused, 13 * SECOND_NS);
    EXPECT_EQ(detail::read_control(SCADA_OK, down, handover, 13 * SECOND_NS),
              ControlRead::DOWN);
}

TEST(FailSafeControl, NotKnownCountsAsDown) {
    Rig rig;
    seen_up(rig);
    EXPECT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::NOT_KNOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    // The journal shows that the process read down with a refusal.
    const auto records = rig.records();
    ASSERT_FALSE(records.empty());
    EXPECT_EQ(records.front().control, ControlRead::NOT_KNOWN);
    EXPECT_EQ(records.front().condition, FailSafeCondition::CONTROL_LOST);
}

// --- Rules 3 and 4 ----------------------------------------------------------

TEST(FailSafeGrace, NothingBeforeTheGraceThenTheSafeWrite) {
    Rig rig;
    EXPECT_FALSE(rig.step(0, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(GRACE_NS - 1, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_TRUE(rig.step(GRACE_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    EXPECT_EQ(rig.write.row, 0U);
    EXPECT_EQ(rig.write.choice.pattern, SAFE_PATTERN);
}

TEST(FailSafeGrace, TheFirstUpEndsTheGrace) {
    Rig rig;
    seen_up(rig);
    EXPECT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

TEST(FailSafeGrace, AfterCountsFromWhenRulesOneAndTwoFirstHeld) {
    CompiledOutput output = make_output();
    output.fail_safe.control_loss_after_ns = 30 * SECOND_NS;
    Rig rig(output);
    seen_up(rig);
    const std::int64_t down_at = 10 * SECOND_NS;
    EXPECT_FALSE(rig.step(down_at, input(ControlRead::DOWN)));
    EXPECT_FALSE(
        rig.step(down_at + 30 * SECOND_NS - 1, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_TRUE(rig.step(down_at + 30 * SECOND_NS, input(ControlRead::DOWN)));
    // An UP in between starts `after` again.
    Rig again(output);
    seen_up(again);
    again.step(down_at, input(ControlRead::DOWN));
    again.step(down_at + SECOND_NS, input(ControlRead::UP));
    EXPECT_FALSE(
        again.step(down_at + 30 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_TRUE(again.step(down_at + 60 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeGrace, AfterCountsFromTheGracesEnd) {
    CompiledOutput output = make_output();
    output.fail_safe.control_loss_after_ns = 30 * SECOND_NS;
    Rig rig(output);
    // Down from the attach on: the grace ends at 60 s, `after` 30 s later.
    EXPECT_FALSE(rig.step(0, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(GRACE_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(
        rig.step(GRACE_NS + 30 * SECOND_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(GRACE_NS + 30 * SECOND_NS, input(ControlRead::DOWN)));
}

// D-380: an AUTO request accepted in this generation proves that its
// controller acted, so the output it may have moved has no grace left. The
// superseding's hold still applies (the default heartbeat timeout, 3 s).
TEST(FailSafeGrace, AnAcceptedAutoRequestEndsTheGrace) {
    Rig rig;
    EXPECT_FALSE(rig.step(SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_AUTO);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(5 * SECOND_NS - 1, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_TRUE(rig.step(5 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

// An operator's or a remote request says nothing about the controller.
TEST(FailSafeGrace, AnOtherSourcesRequestKeepsTheGrace) {
    for (const std::uint8_t source :
         {SCADA_SOURCE_OPERATOR, SCADA_SOURCE_REMOTE}) {
        Rig rig;
        rig.table.order_accepted(0, 2 * SECOND_NS, source);
        rig.table.order_answered(0, true);
        EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
        EXPECT_FALSE(rig.step(GRACE_NS - 1, input(ControlRead::DOWN)));
        EXPECT_TRUE(rig.step(GRACE_NS, input(ControlRead::DOWN)));
    }
}

// The grace stays over when the AUTO request's write failed (the SCADA
// ruling on #612, Q1): the superseding alone is taken back.
TEST(FailSafeGrace, AFailedAutoWriteStillEndsTheGrace) {
    Rig rig;
    rig.table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_AUTO);
    EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_answered(0, false);
    EXPECT_TRUE(rig.step(2 * SECOND_NS + 1, input(ControlRead::DOWN)));
}

// Another request after the AUTO one does not bring the grace back, and an
// attach does (a kept output in a new generation; #612, Q2).
TEST(FailSafeGrace, OnlyAnAttachBringsTheGraceBack) {
    Rig rig;
    rig.table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_AUTO);
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    EXPECT_FALSE(rig.step(6 * SECOND_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(6 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.attach(10 * SECOND_NS);
    EXPECT_FALSE(rig.step(10 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(
        rig.step(10 * SECOND_NS + GRACE_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(10 * SECOND_NS + GRACE_NS, input(ControlRead::DOWN)));
}

// The grace is each output's own: one that no controller moved keeps it.
TEST(FailSafeGrace, AnotherOutputKeepsItsGrace) {
    const CompiledOutput moved = make_output();
    const CompiledOutput left_alone = make_output();
    const std::array<const CompiledOutput*, 2> pointers{&moved, &left_alone};
    FailSafeTable table(pointers, GRACE_NS, 0, 64);
    table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_AUTO);
    for (const std::int64_t now : {2 * SECOND_NS, 5 * SECOND_NS}) {
        table.evaluate(0, now, input(ControlRead::DOWN));
        table.evaluate(1, now, input(ControlRead::DOWN));
    }
    EXPECT_EQ(table.condition(0), FailSafeCondition::CONTROL_LOST);
    EXPECT_EQ(table.condition(1), FailSafeCondition::NONE);
}

// --- A reload in place carries the rows (d2d-2; D-404, SCADA) ------------

// A rig whose row is APPLIED under control lost, at 2 s.
Rig& applied_lost(Rig& rig) {
    seen_up(rig);
    EXPECT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    (void)rig.records();
    return rig;
}

// The same action: the row carries over APPLIED, its condition and its
// grace over; nothing is written again and nothing journalled.
TEST(FailSafeCarry, AnAppliedRowWithTheSameActionStaysApplied) {
    Rig old_rig;
    applied_lost(old_rig);
    Rig rig;
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, 3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
    EXPECT_TRUE(rig.records().empty());
    EXPECT_FALSE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

// The safe value changed: the row goes back to PENDING, journalled, and
// the new value is written once.
TEST(FailSafeCarry, AChangedSafeValueIsWrittenOnce) {
    Rig old_rig;
    applied_lost(old_rig);
    CompiledOutput changed = make_output();
    changed.fail_safe.safe = OrderChoice{
        .list = OrderList::VALUE, .pattern = RELEASE_PATTERN, .width = 1};
    Rig rig(changed);
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, 3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    const std::vector<FailSafeRecord> records = rig.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().from, FailSafeState::APPLIED);
    EXPECT_EQ(records.front().to, FailSafeState::PENDING);
    EXPECT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.write.choice.pattern, RELEASE_PATTERN);
    rig.table.result(0, 3 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_FALSE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
}

// The action is now `hold`: nothing is written, the row stays APPLIED,
// and the change is journalled.
TEST(FailSafeCarry, AnActionNowHoldWritesNothingAndIsJournalled) {
    Rig old_rig;
    applied_lost(old_rig);
    CompiledOutput held = make_output();
    held.fail_safe.on_control_loss = FailSafeAction::HOLD;
    Rig rig(held);
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, 3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    const std::vector<FailSafeRecord> records = rig.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().from, FailSafeState::APPLIED);
    EXPECT_EQ(records.front().to, FailSafeState::APPLIED);
    EXPECT_FALSE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
}

// A grace already over before the reload stays over (C++ on PR 626): the
// row saw control UP at 1 s, inside the grace counted from the attach at 0,
// and is carried at 2 s. A DOWN read at 3 s, still inside that grace, is
// control lost at once: the row's grace flag came with it, and neither the
// carry nor `carry_attach` reset it, since a live reload does not attach.
TEST(FailSafeCarry, AGraceAlreadyOverStaysOver) {
    Rig old_rig;
    seen_up(old_rig);
    Rig rig;
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, 2 * SECOND_NS);
    EXPECT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

// The same for a grace that an AUTO order ended, with no UP ever read
// (D-380; C++ on PR 626): the new table gives the output no grace, and the
// request's hold (3 s here) still counts from the request.
TEST(FailSafeCarry, AGraceAnAutoOrderEndedStaysOver) {
    Rig old_rig;
    old_rig.table.order_accepted(0, SECOND_NS, SCADA_SOURCE_AUTO);
    old_rig.table.order_answered(0, true);
    EXPECT_FALSE(old_rig.step(SECOND_NS, input(ControlRead::DOWN)));
    Rig rig;
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, 2 * SECOND_NS);
    EXPECT_FALSE(rig.step(4 * SECOND_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

// The grace does not start again: the new table, made at the reload long
// after the old one's attach, keeps that attach, so a row carried before
// any UP read sees control lost at once, not a grace later.
TEST(FailSafeCarry, TheGraceDoesNotStartAgain) {
    constexpr std::size_t JOURNAL = 64;
    const Rig old_rig;
    Rig rig(make_output(), JOURNAL, GRACE_NS + SECOND_NS);
    rig.table.carry_attach(old_rig.table);
    rig.table.carry(0, old_rig.table, 0, GRACE_NS + SECOND_NS);
    EXPECT_TRUE(rig.step(GRACE_NS + SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

// --- The ends of control lost -----------------------------------------------

TEST(FailSafeEnds, ControlUpAgainEndsItWithNoWrite) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::NONE);
}

TEST(FailSafeEnds, AModeOtherThanAutoEndsIt) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    const TagReading manual = mode_reading(
        static_cast<std::int64_t>(OutputMode::MANUAL), SCADA_QUALITY_GOOD, 0);
    // A PENDING write is dropped at once.
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN, manual)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_FALSE(rig.step(100 * SECOND_NS, input(ControlRead::DOWN, manual)));
}

TEST(FailSafeEnds, AnAcceptedRequestSupersedesUntilARuleStopsHolding) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    // Still AUTO and down: the request is not undone within its hold (the
    // default heartbeat timeout of 3 s here; D-276).
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(5 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    // Up once, then down again: a new loss of control.
    rig.step(5 * SECOND_NS + 1, input(ControlRead::UP));
    EXPECT_TRUE(rig.step(5 * SECOND_NS + 2, input(ControlRead::DOWN)));
}

TEST(FailSafeEnds, ARequestInTheSameCycleComesFirst) {
    Rig rig;
    seen_up(rig);
    // The request is accepted before the cycle's evaluate, in the cycle in
    // which control is first lost: only the request is written.
    rig.table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    // A request while control is up supersedes nothing later on.
    Rig normal;
    seen_up(normal);
    normal.table.order_accepted(0, 2 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    normal.step(2 * SECOND_NS, input(ControlRead::UP));
    EXPECT_TRUE(normal.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeEnds, AnOrderNotAnsweredOkTakesTheSupersedingBack) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    // The order's write failed: control lost starts again (`after` 0).
    rig.table.order_answered(0, false);
    EXPECT_TRUE(rig.step(3 * SECOND_NS + 1, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

TEST(FailSafeEnds, AnOrderAnsweredOkKeepsTheSuperseding) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(5 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
}

// --- The superseding limit (D-276, DI 0.18) ---------------------------------

// The owner's ruling of 2026-12-09 on #287: a request holds control lost
// off for the longer of `after` and the owner's heartbeat timeout, then
// control lost may start again if no newer request was accepted.
FailSafeInput down_with_heartbeat(std::int64_t heartbeat_ns) {
    FailSafeInput read = input(ControlRead::DOWN);
    read.heartbeat_timeout_ns = heartbeat_ns;
    return read;
}

constexpr std::int64_t HALF_SECOND_NS = SECOND_NS / 2;

TEST(FailSafeSupersedeLimit,
     TheHeartbeatTimeoutBoundsTheHoldWhenAfterIsShorter) {
    Rig rig;  // `after` 0
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(rig.step(3 * SECOND_NS + HALF_SECOND_NS - 1,
                          down_with_heartbeat(HALF_SECOND_NS)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_TRUE(rig.step(3 * SECOND_NS + HALF_SECOND_NS,
                         down_with_heartbeat(HALF_SECOND_NS)));
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

TEST(FailSafeSupersedeLimit, AfterBoundsTheHoldWhenItIsLonger) {
    CompiledOutput output = make_output();
    output.fail_safe.control_loss_after_ns = 2 * SECOND_NS;
    Rig rig(std::move(output));
    seen_up(rig);
    rig.step(2 * SECOND_NS, input(ControlRead::DOWN));
    ASSERT_TRUE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 5 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(
        rig.step(7 * SECOND_NS - 1, down_with_heartbeat(HALF_SECOND_NS)));
    EXPECT_TRUE(rig.step(7 * SECOND_NS, down_with_heartbeat(HALF_SECOND_NS)));
}

TEST(FailSafeSupersedeLimit, ANewerRequestStartsTheHoldAgain) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    rig.step(3 * SECOND_NS + 1, down_with_heartbeat(HALF_SECOND_NS));
    rig.table.order_accepted(0, 3 * SECOND_NS + 400'000'000,
                             SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(rig.step(3 * SECOND_NS + HALF_SECOND_NS,
                          down_with_heartbeat(HALF_SECOND_NS)));
    EXPECT_FALSE(rig.step(3 * SECOND_NS + 900'000'000 - 1,
                          down_with_heartbeat(HALF_SECOND_NS)));
    EXPECT_TRUE(rig.step(3 * SECOND_NS + 900'000'000,
                         down_with_heartbeat(HALF_SECOND_NS)));
}

// A heartbeat timeout not known takes the default of a process, 3 s, the
// longest default (D-276).
TEST(FailSafeSupersedeLimit, AnUnknownHeartbeatTimeoutTakesThreeSeconds) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.order_accepted(0, 3 * SECOND_NS, SCADA_SOURCE_OPERATOR);
    rig.table.order_answered(0, true);
    EXPECT_FALSE(rig.step(6 * SECOND_NS - 1, down_with_heartbeat(0)));
    EXPECT_TRUE(rig.step(6 * SECOND_NS, down_with_heartbeat(0)));
}

// --- States and repeats -----------------------------------------------------

TEST(FailSafeRepeats, OkAppliesAndIsNotRepeated) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_FALSE(rig.step(100 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

// --- Late answers (D-359) ----------------------------------------------------

// A write's attempt: every change of the row's state or condition makes a
// write of the attempt before late.
TEST(FailSafeLate, TheAttemptMovesAtEveryStateOrConditionChange) {
    Rig rig;
    seen_up(rig);
    const std::uint32_t before = rig.table.attempt(0);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    const std::uint32_t sent = rig.table.attempt(0);
    EXPECT_NE(sent, before);  // CONTROL_LOST entered, PENDING
    // Nothing changes while the write is out: the answer is of this attempt.
    rig.table.evaluate(0, 2 * SECOND_NS, input(ControlRead::DOWN));
    EXPECT_EQ(rig.table.attempt(0), sent);
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    EXPECT_NE(rig.table.attempt(0), sent);  // APPLIED
}

// The two changes of state that write their own record in place of the
// STATE record move the attempt too, with that one record only (D-406): a
// helper's answer to a write sent before is late.
TEST(FailSafeLate, TheAttemptMovesWhenTheLevelIsNoLongerKnown) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    ASSERT_EQ(rig.state(), FailSafeState::APPLIED);
    (void)rig.records();
    const std::uint32_t applied = rig.table.attempt(0);
    rig.table.level_unknown(0, 3 * SECOND_NS);
    ASSERT_EQ(rig.state(), FailSafeState::PENDING);
    EXPECT_NE(rig.table.attempt(0), applied);
    const std::vector<FailSafeRecord> records = rig.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().event, FailSafeEvent::LEVEL_UNKNOWN);
}

TEST(FailSafeLate, TheAttemptMovesWhenAReopenAppliesTheRow) {
    Rig rig;
    seen_up(rig);
    rig.step(2 * SECOND_NS, input(ControlRead::DOWN, auto_mode(), false));
    ASSERT_EQ(rig.state(), FailSafeState::PENDING);
    (void)rig.records();
    const std::uint32_t pending = rig.table.attempt(0);
    rig.table.reopened(0, 3 * SECOND_NS, true);
    ASSERT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_NE(rig.table.attempt(0), pending);
    const std::vector<FailSafeRecord> records = rig.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().event, FailSafeEvent::REOPEN);
}

// The condition ends and starts again while a write of the first is out:
// a late OK must not apply the new condition, and is journalled.
TEST(FailSafeLate, ALateOkLeavesTheNewConditionPendingAndIsJournalled) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    const std::uint32_t sent = rig.table.attempt(0);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));   // ended
    ASSERT_TRUE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));  // again
    ASSERT_NE(rig.table.attempt(0), sent);
    (void)rig.records();
    rig.table.late(0, 5 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    const std::vector<FailSafeRecord> records = rig.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].event, FailSafeEvent::LATE_WRITE);
    EXPECT_EQ(records[0].to, FailSafeState::PENDING);
    EXPECT_EQ(records[0].condition, FailSafeCondition::CONTROL_LOST);
}

TEST(FailSafeLate, ALateRefusalCountsNoRefusalAndIsJournalled) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));
    ASSERT_TRUE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    (void)rig.records();
    // Three late refusals: none counts toward max_refusals (3).
    for (int each = 0; each < 3; ++each) {
        rig.table.late(0, 5 * SECOND_NS, HalWriteResult::REFUSED);
    }
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    EXPECT_EQ(rig.records().size(), 3U);
}

TEST(FailSafeLate, ALateNotWrittenIsNotJournalled) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    (void)rig.records();
    rig.table.late(0, 3 * SECOND_NS, HalWriteResult::NOT_WRITTEN);
    EXPECT_TRUE(rig.records().empty());
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

TEST(FailSafeRepeats, ARefusalRepeatsAfterTheRetryAndFailsAtTheMost) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_FALSE(rig.step(now + RETRY_NS - 1, input(ControlRead::DOWN)));
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_EQ(rig.state(), FailSafeState::FAILED);
    EXPECT_FALSE(rig.step(now + 100 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, ATimeoutDoublesTheIntervalUpToAMinute) {
    CompiledOutput output = make_output();
    output.fail_safe.max_refusals = 10;
    Rig rig(output);
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    const std::array<std::int64_t, 5> waits{10, 20, 40, 60, 60};
    for (const std::int64_t wait : waits) {
        rig.table.result(0, now, HalWriteResult::UNKNOWN);
        ASSERT_EQ(rig.state(), FailSafeState::PENDING);
        EXPECT_FALSE(
            rig.step(now + wait * SECOND_NS - 1, input(ControlRead::DOWN)))
            << wait;
        now += wait * SECOND_NS;
        ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN))) << wait;
    }
}

TEST(FailSafeRepeats, AnUnknownCountsAsARefusal) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN))) << i;
        rig.table.result(0, now, HalWriteResult::UNKNOWN);
        now += detail::FAILSAFE_MAX_INTERVAL_NS;
    }
    EXPECT_EQ(rig.state(), FailSafeState::FAILED);
}

TEST(FailSafeRepeats, NotWrittenOnAUsableChannelRepeatsAfterTheRetry) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    // Neither every cycle nor never (the SCADA ruling on PR 349), and not
    // doubled: each repeat comes `failsafe_retry` after the last.
    for (int i = 0; i < 3; ++i) {
        rig.table.result(0, now, HalWriteResult::NOT_WRITTEN);
        EXPECT_FALSE(rig.step(now + 1, input(ControlRead::DOWN))) << i;
        EXPECT_FALSE(rig.step(now + RETRY_NS - 1, input(ControlRead::DOWN)))
            << i;
        now += RETRY_NS;
        ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN))) << i;
    }
}

TEST(FailSafeRepeats, NotWrittenAfterATimeoutRepeatsAfterTheRetryNotDoubled) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::UNKNOWN);  // next in 10 s
    now += 2 * RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::NOT_WRITTEN);
    EXPECT_FALSE(rig.step(now + RETRY_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(now + RETRY_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, ARealReturnAfterNotWrittenSendsAtOnce) {
    Rig rig;
    seen_up(rig);
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::NOT_WRITTEN);
    // Away and back within the retry: sent at the return.
    EXPECT_FALSE(rig.step(3 * SECOND_NS, unusable));
    EXPECT_TRUE(rig.step(3 * SECOND_NS + 1, input(ControlRead::DOWN)));
    // And device_returned() within the retry does the same.
    rig.table.result(0, 3 * SECOND_NS + 1, HalWriteResult::NOT_WRITTEN);
    EXPECT_FALSE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.device_returned(0);
    EXPECT_TRUE(rig.step(4 * SECOND_NS + 1, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, NotWrittenNeverFails) {
    Rig rig;  // max_refusals 3
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN))) << i;
        rig.table.result(0, now, HalWriteResult::NOT_WRITTEN);
        ASSERT_EQ(rig.state(), FailSafeState::PENDING) << i;
        now += RETRY_NS;
    }
    // Nor does it count toward a later refusal's FAILED.
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

TEST(FailSafeRepeats, NoWriteToADeviceNotUsableAndOneAtOnceWhenItReturns) {
    Rig rig;
    seen_up(rig);
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    ASSERT_FALSE(rig.step(2 * SECOND_NS, unusable));
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    ASSERT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 3 * SECOND_NS, HalWriteResult::REFUSED);
    // Gone and back within the retry: sent again at once.
    rig.step(4 * SECOND_NS, unusable);
    EXPECT_TRUE(rig.step(4 * SECOND_NS + 1, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, AChannelNeverOpenedStaysPendingAndNeverFails) {
    Rig rig;
    seen_up(rig);
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    for (std::int64_t second = 2; second < 10'000; second += 7) {
        ASSERT_FALSE(rig.step(second * SECOND_NS, unusable));
    }
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

// --- A channel gone (13.5; the committee's rule 1 on #525, D-351) ----------

// The level an applied write set is no longer known: APPLIED goes back to
// PENDING with one LEVEL_UNKNOWN record, nothing goes while the device is
// away, and the write goes at once at its return, journalled as a first.
TEST(FailSafeLevelUnknown, AnAppliedRowIsPendingAgainAndSentAtTheReturn) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    ASSERT_EQ(rig.state(), FailSafeState::APPLIED);
    (void)rig.records();
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    rig.step(3 * SECOND_NS, unusable);
    rig.table.level_unknown(0, 3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    const std::vector<FailSafeRecord> ended = rig.records();
    ASSERT_EQ(ended.size(), 1U);
    EXPECT_EQ(ended.front().event, FailSafeEvent::LEVEL_UNKNOWN);
    EXPECT_EQ(ended.front().from, FailSafeState::APPLIED);
    EXPECT_EQ(ended.front().to, FailSafeState::PENDING);
    EXPECT_EQ(ended.front().condition, FailSafeCondition::CONTROL_LOST);
    EXPECT_EQ(ended.front().mono_ns, 3 * SECOND_NS);
    EXPECT_FALSE(rig.step(100 * SECOND_NS, unusable));
    // Back well within the retry: sent at once.
    ASSERT_TRUE(rig.step(100 * SECOND_NS + 1, input(ControlRead::DOWN)));
    const std::vector<FailSafeRecord> sent = rig.records();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent.front().event, FailSafeEvent::FIRST_WRITE);
    rig.table.result(0, 100 * SECOND_NS + 1, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

// It starts afresh: the refusals counted before the APPLIED do not carry.
TEST(FailSafeLevelUnknown, TheRefusalsStartAgain) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    rig.table.result(0, now, HalWriteResult::REFUSED);
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::OK);
    rig.table.level_unknown(0, now);
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);  // one of three, not three
}

// Only APPLIED changes: PENDING still waits, FAILED has stopped trying,
// and NONE claims nothing. None of them is journalled.
TEST(FailSafeLevelUnknown, EveryOtherStateIsLeftAsItIs) {
    Rig none;
    seen_up(none);
    none.table.level_unknown(0, 2 * SECOND_NS);
    EXPECT_EQ(none.state(), FailSafeState::NONE);
    EXPECT_TRUE(none.records().empty());

    Rig pending;
    seen_up(pending);
    ASSERT_TRUE(pending.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    (void)pending.records();
    pending.table.level_unknown(0, 2 * SECOND_NS);
    EXPECT_EQ(pending.state(), FailSafeState::PENDING);
    EXPECT_TRUE(pending.records().empty());

    Rig failed;
    seen_up(failed);
    ASSERT_TRUE(failed.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    failed.table.limit_spent(0, 2 * SECOND_NS);
    ASSERT_EQ(failed.state(), FailSafeState::FAILED);
    (void)failed.records();
    failed.table.level_unknown(0, 3 * SECOND_NS);
    EXPECT_EQ(failed.state(), FailSafeState::FAILED);
    EXPECT_TRUE(failed.records().empty());
}

// A row that ends had its one write answered, and its line is released
// next: nothing is sent again (D-353).
TEST(FailSafeLevelUnknown, ARowThatEndsIsLeftApplied) {
    Rig rig;
    seen_up(rig);
    rig.table.end(0, 2 * SECOND_NS);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::UP)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    ASSERT_EQ(rig.state(), FailSafeState::APPLIED);
    (void)rig.records();
    rig.table.level_unknown(0, 3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_TRUE(rig.records().empty());
}

// --- A channel opened again (13.5; the committee on #525, D-351) ---------

// `taken` is one REOPEN record, `from` to `after`.
::testing::AssertionResult one_reopen(const std::vector<FailSafeRecord>& taken,
                                      FailSafeState from, FailSafeState after) {
    if (taken.size() != 1) {
        return ::testing::AssertionFailure() << taken.size() << " records";
    }
    const FailSafeRecord& record = taken.front();
    if (record.event != FailSafeEvent::REOPEN || record.from != from ||
        record.to != after) {
        return ::testing::AssertionFailure()
               << "event " << static_cast<int>(record.event) << ", from "
               << static_cast<int>(record.from) << " to "
               << static_cast<int>(record.to);
    }
    return ::testing::AssertionSuccess();
}

// The reopen's open at the safe value is the row's write: PENDING goes to
// APPLIED with one REOPEN record, and nothing is sent at the return.
TEST(FailSafeReopened, ThePendingSafeRowIsAppliedByTheOpen) {
    Rig rig;
    seen_up(rig);
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    rig.step(2 * SECOND_NS, unusable);
    ASSERT_EQ(rig.state(), FailSafeState::PENDING);
    (void)rig.records();
    rig.table.reopened(0, 3 * SECOND_NS, true);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_TRUE(one_reopen(rig.records(), FailSafeState::PENDING,
                           FailSafeState::APPLIED));
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

// An open that did not request the safe value (`opened_at_safe` false), or
// a row whose action is another value (`release`), keeps it PENDING: its
// write goes at the return. Only the second open set the level, so only it
// has a record (#640, D-399).
TEST(FailSafeReopened, AnotherValueOrAnOpenAtHoldStaysPending) {
    Rig rig;
    seen_up(rig);
    const auto unusable = input(ControlRead::DOWN, auto_mode(), false);
    rig.step(2 * SECOND_NS, unusable);
    (void)rig.records();
    rig.table.reopened(0, 3 * SECOND_NS, false);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    EXPECT_TRUE(rig.records().empty());
    EXPECT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));

    CompiledOutput releasing = make_output();
    releasing.fail_safe.on_control_loss = FailSafeAction::RELEASE;
    Rig release(releasing);
    seen_up(release);
    release.step(2 * SECOND_NS, unusable);
    (void)release.records();
    release.table.reopened(0, 3 * SECOND_NS, true);
    EXPECT_EQ(release.state(), FailSafeState::PENDING);
    EXPECT_TRUE(one_reopen(release.records(), FailSafeState::PENDING,
                           FailSafeState::PENDING));
    EXPECT_TRUE(release.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

// A FAILED row by its three refusals (max_refusals) at `now`, moved on.
Rig& failed_by_refusals(Rig& rig, std::int64_t& now) {
    seen_up(rig);
    for (int refusal = 0; refusal < 3; ++refusal) {
        EXPECT_TRUE(rig.step(now, input(ControlRead::DOWN)));
        rig.table.result(0, now, HalWriteResult::REFUSED);
        now += RETRY_NS;
    }
    EXPECT_EQ(rig.state(), FailSafeState::FAILED);
    return rig;
}

// A FAILED row starts again at a reopen that succeeded: PENDING with a
// STATE record, its refusals reset, so at an open at hold it is sent at
// the return and two refusals do not make it FAILED again.
TEST(FailSafeReopened, AFailedRowStartsAfresh) {
    Rig rig;
    std::int64_t now = 2 * SECOND_NS;
    failed_by_refusals(rig, now);
    (void)rig.records();
    rig.table.reopened(0, now, false);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    const std::vector<FailSafeRecord> taken = rig.records();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_EQ(taken.front().event, FailSafeEvent::STATE);
    EXPECT_EQ(taken.front().from, FailSafeState::FAILED);
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
}

// The same at an open at the safe value: APPLIED by the open.
TEST(FailSafeReopened, AFailedRowIsAppliedByAnOpenAtItsSafeValue) {
    Rig rig;
    std::int64_t now = 2 * SECOND_NS;
    failed_by_refusals(rig, now);
    rig.table.reopened(0, now, true);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

// A row in normal control: the open moved the line, so it has its record,
// and the row still claims nothing (#640, D-399). A control loss after it is
// written as any.
TEST(FailSafeReopened, ARowInNormalControlHasItsRecordAndStaysNone) {
    Rig rig;
    seen_up(rig);
    rig.table.reopened(0, 2 * SECOND_NS, true);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    const std::vector<FailSafeRecord> taken = rig.records();
    ASSERT_TRUE(one_reopen(taken, FailSafeState::NONE, FailSafeState::NONE));
    EXPECT_EQ(taken.front().condition, FailSafeCondition::NONE);
    EXPECT_EQ(taken.front().mono_ns, 2 * SECOND_NS);
    EXPECT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

// The same for a condition whose action is `hold`: NONE, and the record
// names the condition.
TEST(FailSafeReopened, ARowThatHoldsHasItsRecordWithItsCondition) {
    CompiledOutput holding = make_output();
    holding.fail_safe.on_control_loss = FailSafeAction::HOLD;
    Rig rig(holding);
    seen_up(rig);
    EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    (void)rig.records();
    rig.table.reopened(0, 3 * SECOND_NS, true);
    const std::vector<FailSafeRecord> taken = rig.records();
    ASSERT_TRUE(one_reopen(taken, FailSafeState::NONE, FailSafeState::NONE));
    EXPECT_EQ(taken.front().condition, FailSafeCondition::CONTROL_LOST);
    EXPECT_EQ(taken.front().control, ControlRead::DOWN);
}

// A row in normal control whose open was not at the safe value: no record.
TEST(FailSafeReopened, AnOpenAtHoldHasNoRecord) {
    Rig rig;
    seen_up(rig);
    rig.table.reopened(0, 2 * SECOND_NS, false);
    EXPECT_TRUE(rig.records().empty());
}

// A row that ends has its record too, stays PENDING, and its one write
// still goes.
TEST(FailSafeReopened, ARowThatEndsHasItsRecordAndItsWriteStillGoes) {
    Rig rig;
    seen_up(rig);
    rig.table.end(0, 2 * SECOND_NS);
    ASSERT_EQ(rig.state(), FailSafeState::PENDING);
    (void)rig.records();
    rig.table.reopened(0, 3 * SECOND_NS, true);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    EXPECT_TRUE(one_reopen(rig.records(), FailSafeState::PENDING,
                           FailSafeState::PENDING));
    EXPECT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, ASpentWriteLimitFails) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.limit_spent(0, 2 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::FAILED);
    EXPECT_FALSE(rig.step(100 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeRepeats, AHeldOutputNeverGetsAWrite) {
    CompiledOutput output = make_output();
    output.held = "the protocol cannot write it";
    Rig rig(output);
    seen_up(rig);
    for (std::int64_t second = 2; second < 1'000; second += 3) {
        ASSERT_FALSE(rig.step(second * SECOND_NS, input(ControlRead::DOWN)));
    }
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    rig.table.shutdown(2'000 * SECOND_NS);
    EXPECT_FALSE(rig.step(2'000 * SECOND_NS, input(ControlRead::DOWN)));
}

// --- Actions and precedence -------------------------------------------------

TEST(FailSafeActions, HoldWritesNothing) {
    CompiledOutput output = make_output();
    output.fail_safe.on_control_loss = FailSafeAction::HOLD;
    Rig rig(output);
    seen_up(rig);
    EXPECT_FALSE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::CONTROL_LOST);
}

TEST(FailSafeActions, ReleaseWritesTheReleaseValue) {
    CompiledOutput output = make_output();
    output.fail_safe.on_control_loss = FailSafeAction::RELEASE;
    Rig rig(output);
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.write.choice.pattern, RELEASE_PATTERN);
}

TEST(FailSafeActions, ShutdownComesBeforeControlLost) {
    CompiledOutput output = make_output();
    output.fail_safe.on_control_loss = FailSafeAction::RELEASE;
    output.fail_safe.on_shutdown = FailSafeAction::SAFE;
    Rig rig(output);
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.shutdown(3 * SECOND_NS);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    ASSERT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.write.choice.pattern, SAFE_PATTERN);
    // Control coming back does not end the stop's condition.
    rig.table.result(0, 3 * SECOND_NS, HalWriteResult::OK);
    rig.step(4 * SECOND_NS, input(ControlRead::UP));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

TEST(FailSafeActions, AHoldAtShutdownWinsOverControlLost) {
    CompiledOutput output = make_output();
    output.fail_safe.on_shutdown = FailSafeAction::HOLD;
    Rig rig(output);
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.shutdown(3 * SECOND_NS);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::DOWN)));
}

TEST(FailSafeActions, TheGenerationLimitSendsAHoldOutputSafe) {
    CompiledOutput output = make_output();
    output.fail_safe.on_control_loss = FailSafeAction::RELEASE;
    ASSERT_EQ(output.fail_safe.on_generation_change, FailSafeAction::HOLD);
    Rig rig(output);
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.generation_limit(3 * SECOND_NS);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::GENERATION);
    ASSERT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));
    EXPECT_EQ(rig.write.choice.pattern, SAFE_PATTERN);
    // The stop comes before the generation change.
    rig.table.shutdown(4 * SECOND_NS);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    rig.table.generation_limit(5 * SECOND_NS);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
}

// How many steps of `rig`, one a second from `from` to `until` with control
// up, write.
int writes_in(Rig& rig, std::int64_t from, std::int64_t until) {
    int writes = 0;
    for (std::int64_t now = from; now <= until; now += SECOND_NS) {
        writes += rig.step(now, input(ControlRead::UP)) ? 1 : 0;
    }
    return writes;
}

// c71 of #136 (D-367): `on_generation_change: safe` holds while the change
// runs and goes safe only once it exceeds its limit, as a `hold` output
// does (driver interface 8.13.2, G6).
TEST(FailSafeActions, ASafeOutputHoldsUntilTheGenerationLimit) {
    CompiledOutput output = make_output();
    output.fail_safe.on_generation_change = FailSafeAction::SAFE;
    Rig rig(output);
    seen_up(rig);
    // Steps before the limit, the change running: none writes.
    EXPECT_EQ(writes_in(rig, 2 * SECOND_NS, 30 * SECOND_NS), 0);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::NONE);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    rig.table.generation_limit(31 * SECOND_NS);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::GENERATION);
    ASSERT_TRUE(rig.step(31 * SECOND_NS, input(ControlRead::UP)));
    EXPECT_EQ(rig.write.choice.pattern, SAFE_PATTERN);
}

TEST(FailSafeActions, TheStopComesBeforeTheGenerationLimit) {
    CompiledOutput output = make_output();
    output.fail_safe.on_shutdown = FailSafeAction::RELEASE;
    Rig rig(output);
    seen_up(rig);
    rig.table.generation_limit(2 * SECOND_NS);
    rig.table.shutdown(3 * SECOND_NS);
    ASSERT_TRUE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    EXPECT_EQ(rig.write.choice.pattern, RELEASE_PATTERN);
    rig.table.result(0, 3 * SECOND_NS, HalWriteResult::OK);
    ASSERT_FALSE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
}

TEST(FailSafeActions, AHoldAtShutdownWinsOverTheGenerationLimit) {
    CompiledOutput output = make_output();
    output.fail_safe.on_shutdown = FailSafeAction::HOLD;
    Rig rig(output);
    seen_up(rig);
    rig.table.shutdown(2 * SECOND_NS);
    rig.table.generation_limit(3 * SECOND_NS);
    EXPECT_FALSE(rig.step(3 * SECOND_NS, input(ControlRead::UP)));
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::SHUTDOWN);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_FALSE(rig.step(100 * SECOND_NS, input(ControlRead::DOWN)));
}

// A write that `rig` sends at `now`, refused; the time of its repeat.
std::int64_t send_refused(Rig& rig, std::int64_t now) {
    EXPECT_TRUE(rig.step(now, input(ControlRead::DOWN))) << now;
    rig.table.result(0, now, HalWriteResult::REFUSED);
    return now + RETRY_NS;
}

TEST(FailSafeActions, OrdersAreRefusedUnderAStopOrGenerationThatWrites) {
    Rig rig;
    seen_up(rig);
    EXPECT_FALSE(rig.table.refuses_orders(0));
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.table.refuses_orders(0));  // control lost: superseded
    rig.table.generation_limit(3 * SECOND_NS);
    EXPECT_TRUE(rig.table.refuses_orders(0));
    rig.table.shutdown(4 * SECOND_NS);
    EXPECT_TRUE(rig.table.refuses_orders(0));
    // A stop that holds writes nothing, so nothing is protected.
    CompiledOutput output = make_output();
    output.fail_safe.on_shutdown = FailSafeAction::HOLD;
    Rig holding(output);
    holding.table.shutdown(SECOND_NS);
    EXPECT_FALSE(holding.table.refuses_orders(0));
}

TEST(FailSafeActions, ANewConditionStartsWithNoRefusalCounted) {
    Rig rig;  // max_refusals 3
    seen_up(rig);
    std::int64_t now = send_refused(rig, 2 * SECOND_NS);
    now = send_refused(rig, now);
    ASSERT_EQ(rig.state(), FailSafeState::PENDING);
    rig.table.shutdown(now);
    now = send_refused(rig, now);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    now = send_refused(rig, now);
    EXPECT_EQ(rig.state(), FailSafeState::PENDING);
    send_refused(rig, now);
    EXPECT_EQ(rig.state(), FailSafeState::FAILED);
}

TEST(FailSafeActions, ANewConditionStartsWithTheRetryInterval) {
    CompiledOutput output = make_output();
    output.fail_safe.max_refusals = 10;
    Rig rig(output);
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::UNKNOWN);
    now += 10 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::UNKNOWN);  // next in 20 s
    rig.table.shutdown(now);
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    EXPECT_FALSE(rig.step(now + RETRY_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(now + RETRY_NS, input(ControlRead::DOWN)));
}

// --- Attach -----------------------------------------------------------------

TEST(FailSafeAttach, AReattachClearsEveryStateAndStartsTheGraceAgain) {
    Rig rig;
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    rig.table.generation_limit(3 * SECOND_NS);
    const std::int64_t attach = 10 * SECOND_NS;
    rig.table.attach(attach);
    EXPECT_EQ(rig.state(), FailSafeState::NONE);
    EXPECT_EQ(rig.table.condition(0), FailSafeCondition::NONE);
    // Down all along: nothing until the new grace has passed.
    EXPECT_FALSE(rig.step(attach, input(ControlRead::DOWN)));
    EXPECT_FALSE(rig.step(attach + GRACE_NS - 1, input(ControlRead::DOWN)));
    EXPECT_TRUE(rig.step(attach + GRACE_NS, input(ControlRead::DOWN)));
}

// --- Journal ----------------------------------------------------------------

TEST(FailSafeJournal, TheFirstWriteAndEveryChangeButNoRepeat) {
    Rig rig;
    seen_up(rig);
    std::int64_t now = 2 * SECOND_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::REFUSED);
    now += RETRY_NS;
    ASSERT_TRUE(rig.step(now, input(ControlRead::DOWN)));
    rig.table.result(0, now, HalWriteResult::OK);
    rig.step(now + SECOND_NS, input(ControlRead::UP));
    const auto records = rig.records();
    ASSERT_EQ(records.size(), 4U);
    EXPECT_EQ(records[0].event, FailSafeEvent::STATE);
    EXPECT_EQ(records[0].from, FailSafeState::NONE);
    EXPECT_EQ(records[0].to, FailSafeState::PENDING);
    EXPECT_EQ(records[0].control, ControlRead::DOWN);
    EXPECT_EQ(records[1].event, FailSafeEvent::FIRST_WRITE);
    EXPECT_EQ(records[1].mono_ns, 2 * SECOND_NS);
    EXPECT_EQ(records[2].to, FailSafeState::APPLIED);
    EXPECT_EQ(records[3].to, FailSafeState::NONE);
    EXPECT_EQ(rig.table.unjournalled(), 0U);
}

TEST(FailSafeJournal, AFullRingNeverHoldsBackTheWrite) {
    Rig rig(make_output(), 1);
    seen_up(rig);
    ASSERT_TRUE(rig.step(2 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 2 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    // PENDING went in; FIRST_WRITE and APPLIED found the ring full.
    EXPECT_EQ(rig.table.unjournalled(), 2U);
    // A new loss of control with the ring still full: written all the same.
    rig.step(3 * SECOND_NS, input(ControlRead::UP));
    ASSERT_TRUE(rig.step(4 * SECOND_NS, input(ControlRead::DOWN)));
    rig.table.result(0, 4 * SECOND_NS, HalWriteResult::OK);
    EXPECT_EQ(rig.state(), FailSafeState::APPLIED);
    EXPECT_EQ(rig.table.unjournalled(), 6U);
    EXPECT_EQ(rig.records().size(), 1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
