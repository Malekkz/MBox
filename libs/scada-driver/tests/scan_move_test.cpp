// 13.1's move of a scan-thread channel to a helper (driver interface
// contract 13.1, 11.3; D-359, D-410; #107 slice 107-f2b-2): the scan stores
// MOVING after the cycle the slow-call rule held in, makes no further HAL
// call on the channel, and takes it up on the helper once the main thread
// stored OPEN; or again itself, never to move, if no helper could be had.
// The test plays the main thread and the helper, so that each step is
// deterministic. Review by a person: fail-safe output behaviour, command
// handling.
#include "channel_opener.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "hal_fixture.h"
#include "helper_mailbox.h"
#include "scada/common/fd.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "sim_transport.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::ControlRead;
using detail::FailSafeEvent;
using detail::FailSafeRecord;
using detail::FailSafeState;
using detail::OpenStatus;
using detail::Order;
using detail::OrderLink;
using detail::ScanChannel;
using detail::ScanEngine;
using detail::TakeOver;
using test::compile_with;
using test::ControlHost;
using test::HalCompiled;
using test::RecordingTags;
using test::StepClock;
using test::TestHal;
using test::TestLines;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::size_t CAPACITY = 8;
constexpr std::int64_t PERIOD_NS = 10'000'000;
constexpr std::int64_t SLOW_NS = 2 * detail::SLOW_HAL_CALL_NS;
constexpr std::int64_t GRACE_NS = 60'000'000'000;
constexpr std::uint32_t BUTTON = 0;  // d1's points
constexpr std::uint32_t LAMP = 1;
constexpr std::uint32_t LAMP_LINE = 5;

// d1 with an input; with `outputs`, also an output whose control loss
// writes it safe at once, as the fail-safe tests have it.
std::string tree(bool outputs) {
    const std::string button =
        "          - { name: button, address: { line: 3, direction: "
        "input } }\n";
    if (!outputs) {
        return test::one_device(button);
    }
    return test::one_device(
               button +
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: safe, after: 0s }, "
           "on_generation_change: hold }\n";
}

// The channel handed over on the scan thread with its rule armed, as the
// opener hands an `auto` channel that serves no output over (D-410, D-411),
// and taken over by a fast read. Each slow read takes SLOW_NS on the test's
// clock.
class ScanMoveTest : public ::testing::Test {
protected:
    // The channel has the mailbox the opener gives every channel.
    [[nodiscard]] virtual bool mailboxed() const { return true; }
    // The channel serves an output: only the engine-level tests below.
    [[nodiscard]] virtual bool outputs() const { return false; }

    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, tree(outputs()));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get()).ok());
        slot_.hand_over(state_.get(), false, test::TEST_CALL_BOUND_NS,
                        TakeOver::START, true);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &slot_,
                        .mailbox = mailboxed() ? &mailbox_ : nullptr,
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(
            hal_, channels, clock_,
            detail::FailSafeSettings{.grace_ns = GRACE_NS,
                                     .journal_capacity = 64});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
        engine_->arm_slow_rule(true);
        lines_.before_read = [this] {
            if (slow_) {
                clock_.advance(SLOW_NS);
            }
        };
        host_.set(true, ControlRead::UP);
        scan();  // taken over
    }
    void TearDown() override { EXPECT_EQ(lines_.forbidden_calls, 0U); }

    // One scan a period later.
    void scan() {
        clock_.advance(PERIOD_NS);
        engine_->scan();
    }
    // `count` scans, each with a slow read.
    void slow_scans(int count) {
        slow_ = true;
        for (int each = 0; each < count; ++each) {
            scan();
        }
        slow_ = false;
    }
    // The rule held: MOVING, and from here every HAL call outside serve()
    // is the scan's, which it must not make (D-410).
    void moving() {
        slow_scans(3);
        ASSERT_EQ(slot_.status(), OpenStatus::MOVING);
        lines_.forbid_calls = true;
    }
    // A rebuild in place (d2d-2): an engine over the same channel, `slot`
    // handed its open state, that carries this one's state (`carry_from`)
    // and replaces it, its slow-call rule armed.
    void rebuild_onto(detail::ChannelSlot& slot) {
        // The rebuilt engine, over the same channel, handed the open state.
        slot.hand_over(state_.get(), false, test::TEST_CALL_BOUND_NS,
                       TakeOver::HANDED, true);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &slot,
                        .mailbox = &mailbox_,
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made =
            ScanEngine::create(hal_, channels, clock_,
                               detail::FailSafeSettings{.grace_ns = GRACE_NS,
                                                        .journal_capacity = 64},
                               false);
        ASSERT_TRUE(made.ok());
        std::unique_ptr<ScanEngine> next = std::move(made).value();
        std::vector<detail::EngineCarry> carry(1);
        carry.front().old_channel = 0;
        for (std::uint32_t point = 0;
             point < config_.channels.at(0).devices.at(0).points.size();
             ++point) {
            carry.front().old_points.push_back(point);
        }
        next->carry_from(*engine_, carry);
        next->arm_slow_rule(true);
        engine_ = std::move(next);
    }
    // `count` scans a period apart.
    void scans(int count) {
        for (int each = 0; each < count; ++each) {
            scan();
        }
    }
    // `count` scans, each followed by the helper's turn; the outcomes
    // answered meanwhile.
    [[nodiscard]] std::vector<detail::Outcome> scans_served(int count) {
        std::vector<detail::Outcome> answered;
        for (int each = 0; each < count; ++each) {
            scan();
            const std::vector<detail::Outcome> taken = outcomes();
            answered.insert(answered.end(), taken.begin(), taken.end());
            (void)serve();
        }
        return answered;
    }
    // The main thread's part: the state given to the helper (the test
    // serves its mailbox), then OPEN on the helper.
    void moved() { slot_.moved(); }
    // The helper's turn: the only HAL calls of the channel once it moved.
    bool serve() {
        lines_.forbid_calls = false;
        const bool served = detail::serve_request(hal_, config_.channels.at(0),
                                                  *state_, mailbox_, clock_);
        lines_.forbid_calls = true;
        return served;
    }

    [[nodiscard]] Order lamp_on(std::int64_t expiry_in_ns) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = LAMP;
        made.output = 0;
        made.list = OrderList::ON;
        made.epoch = link_.device(0).epoch();
        made.request.source = SCADA_SOURCE_OPERATOR;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + expiry_in_ns;
        made.value.written = bool_value(true);
        return made;
    }
    [[nodiscard]] Order read_now(std::int64_t expiry_in_ns) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = BUTTON;
        made.output = detail::NO_OUTPUT;
        made.epoch = link_.device(0).epoch();
        made.request.operation = SCADA_OP_READ_NOW;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + expiry_in_ns;
        return made;
    }
    [[nodiscard]] std::vector<detail::Outcome> outcomes() {
        std::vector<detail::Outcome> taken;
        detail::Outcome outcome{};
        while (link_.take_outcome(outcome)) {
            taken.push_back(outcome);
        }
        return taken;
    }
    [[nodiscard]] std::vector<FailSafeRecord> journal() {
        std::vector<FailSafeRecord> records;
        FailSafeRecord record{};
        while (engine_->take_fail_safe_record(record)) {
            records.push_back(record);
        }
        return records;
    }
    [[nodiscard]] detail::ScanCounts counts() const {
        return engine_->counts(0);
    }
    // The journal's records of `event`, and for STATE only those to `state`.
    [[nodiscard]] static std::ptrdiff_t events(
        const std::vector<FailSafeRecord>& records, FailSafeEvent event,
        FailSafeState state = FailSafeState::APPLIED) {
        return std::ranges::count_if(
            records, [&](const FailSafeRecord& record) {
                return record.event == event &&
                       (event != FailSafeEvent::STATE || record.to == state);
            });
    }
    // The device kept its epoch and state, and no device state was
    // published: the move is no take-over (D-410).
    void expect_device_kept(std::uint64_t epoch, std::size_t published) {
        EXPECT_EQ(link_.device(0).epoch(), epoch);
        EXPECT_EQ(link_.device(0).state(), DeviceStatus::RUNNING);
        EXPECT_EQ(tags_.states().size(), published);
    }
    [[nodiscard]] std::uint32_t safe_writes() const {
        return lines_.lines[LAMP_LINE].safe_writes;
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive, named as in the other scan fixtures
    TestLines lines_;
    TestHal hal_{lines_};
    StepClock clock_;
    detail::ChannelSlot slot_;
    detail::HelperMailbox mailbox_{2, 2};
    RecordingTags tags_;
    OrderLink link_{CAPACITY, 1};
    ControlHost host_;
    std::unique_ptr<ScanEngine> engine_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)

private:
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    std::uint64_t tickets_ = 0;
    bool slow_ = false;
};

// MOVING is stored at the end of the cycle the third slow call fell in, not
// before; the window it held in is kept for the record (D-410).
TEST_F(ScanMoveTest, TheRuleMovesTheChannelAtTheEndOfTheCycleItHeldIn) {
    slow_scans(2);
    EXPECT_EQ(slot_.status(), OpenStatus::OPEN);
    EXPECT_FALSE(counts().move_wanted);
    slow_scans(1);
    EXPECT_EQ(slot_.status(), OpenStatus::MOVING);
    EXPECT_TRUE(counts().move_wanted);
    EXPECT_EQ(counts().move_window_cycles, 2U);
}

// A reload in place (d2d-2; C++'s ruling on PR 683): the rebuilt engine's
// slow-call window starts empty, as a generation change's does; the carry
// keeps the channel's state, not its slow calls. Two slow reads before the
// rebuild and one after move nothing; three after it do, and the rebuilt
// engine's count holds only its own.
TEST_F(ScanMoveTest, ARebuildStartsTheSlowCallWindowAgain) {
    slow_scans(2);
    ASSERT_EQ(slot_.status(), OpenStatus::OPEN);
    detail::ChannelSlot next_slot;
    rebuild_onto(next_slot);
    scan();  // taken over
    slow_scans(1);
    EXPECT_EQ(next_slot.status(), OpenStatus::OPEN);
    EXPECT_EQ(engine_->counts(0).scan_slow_calls, 1U);
    slow_scans(2);
    EXPECT_EQ(next_slot.status(), OpenStatus::MOVING);
    EXPECT_EQ(engine_->counts(0).scan_slow_calls, 3U);
}

// While MOVING the scan makes no HAL call on the channel, whatever the
// cycles that pass; once OPEN on the helper, its calls go through the
// mailbox. Not a take-over: the device keeps its state and epoch, and no
// device state is published (D-410).
TEST_F(ScanMoveTest, WhileMovingTheScanMakesNoCallAndKeepsTheDevice) {
    const std::uint64_t epoch = link_.device(0).epoch();
    const std::size_t published = tags_.states().size();
    moving();
    scans(5);
    EXPECT_EQ(slot_.status(), OpenStatus::MOVING);
    EXPECT_FALSE(mailbox_.in_flight());
    const std::uint64_t reads = counts().reads;
    moved();
    scan();
    EXPECT_TRUE(mailbox_.in_flight());
    ASSERT_TRUE(serve());
    scan();
    EXPECT_EQ(counts().reads, reads + 1);
    expect_device_kept(epoch, published);
    EXPECT_FALSE(counts().slow_rule_armed);
}

// Engine-level tests of a state the opener forbids: a channel that serves
// an output is never handed over movable, so it never moves (D-411). The
// test hands it over movable itself, to check that the engine still keeps
// orders, READ_NOWs, fail-safe writes and the stop right while MOVING, if
// that rule is ever changed.
class ScanMoveOutputEngineTest : public ScanMoveTest {
protected:
    [[nodiscard]] bool outputs() const override { return true; }
};

// An order taken while MOVING waits in `pending`, is written by the
// helper's first exchange, and is answered once.
TEST_F(ScanMoveOutputEngineTest,
       AnOrderTakenWhileMovingIsWrittenByTheHelperOnce) {
    moving();
    Order order = lamp_on(10'000'000'000);
    ASSERT_TRUE(link_.admit(order));
    scans(3);
    EXPECT_TRUE(outcomes().empty());
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    moved();
    scan();  // posted with the order
    ASSERT_TRUE(serve());
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    const std::vector<detail::Outcome> answered = scans_served(5);
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].ticket, order.ticket);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_OK);
}

// An order and a READ_NOW taken while MOVING end at their own expiry, not
// at the helper's first exchange: nothing of either is sent (D-410, Q2's
// third condition).
TEST_F(ScanMoveOutputEngineTest,
       OrdersAndReadNowsKeepTheirOwnExpiryWhileMoving) {
    moving();
    Order order = lamp_on(15'000'000);
    Order read = read_now(15'000'000);
    ASSERT_TRUE(link_.admit(order));
    ASSERT_TRUE(link_.admit(read));
    scan();  // 10 ms: both wait
    EXPECT_TRUE(outcomes().empty());
    scan();  // 20 ms: both past their expiry
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 2U);
    EXPECT_TRUE(
        std::ranges::none_of(answered, [](const detail::Outcome& outcome) {
            return outcome.status == SCADA_RESULT_OK;
        }));
    moved();
    EXPECT_TRUE(scans_served(3).empty());
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// A fail-safe write that falls due while MOVING: its row goes PENDING at
// once, its write goes at the helper's first exchange, and the journal has
// one first write and one APPLIED (D-410, Q2's second condition).
TEST_F(ScanMoveOutputEngineTest,
       AFailSafeWriteDueWhileMovingGoesAtTheFirstExchangeOnce) {
    lines_.lines[LAMP_LINE].level = true;
    moving();
    (void)journal();
    host_.set(true, ControlRead::DOWN);
    scan();
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::PENDING);
    scan();
    EXPECT_EQ(safe_writes(), 0U);
    moved();
    scan();  // the safe write posted
    ASSERT_TRUE(serve());
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    scan();
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::APPLIED);
    (void)serve();
    (void)scans_served(3);
    EXPECT_EQ(safe_writes(), 1U);
    const std::vector<FailSafeRecord> records = journal();
    EXPECT_EQ(events(records, FailSafeEvent::FIRST_WRITE), 1);
    EXPECT_EQ(events(records, FailSafeEvent::STATE, FailSafeState::APPLIED), 1);
}

// The stop asked while MOVING: the scan writes nothing itself, and the
// output's `on_shutdown` goes at the helper's first exchange.
TEST_F(ScanMoveOutputEngineTest, TheStopWhileMovingIsWrittenThroughTheHelper) {
    lines_.lines[LAMP_LINE].level = true;
    moving();
    engine_->request_fail_safe_shutdown();
    scan();
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::PENDING);
    EXPECT_EQ(safe_writes(), 0U);
    moved();
    scan();
    ASSERT_TRUE(serve());
    scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::APPLIED);
}

// No helper could be had: the slot is OPEN on the scan thread again, which
// calls the HAL again and never moves the channel, however slow.
TEST_F(ScanMoveTest, WithNoHelperTheChannelStaysAndNeverMovesAgain) {
    moving();
    slot_.stays();
    lines_.forbid_calls = false;
    const std::uint64_t reads = counts().reads;
    scan();
    EXPECT_EQ(counts().reads, reads + 1);
    slow_scans(5);
    EXPECT_EQ(slot_.status(), OpenStatus::OPEN);
    EXPECT_FALSE(counts().slow_rule_armed);
    EXPECT_FALSE(mailbox_.in_flight());
}

// A channel with no mailbox has no way to a helper: the scan never marks
// it MOVING, and keeps calling the HAL itself (D-410). Only a test builds
// one; the opener gives every channel a mailbox.
class ScanNoMailboxMoveTest : public ScanMoveTest {
protected:
    [[nodiscard]] bool mailboxed() const override { return false; }
};

TEST_F(ScanNoMailboxMoveTest, AChannelWithNoMailboxNeverMoves) {
    slow_scans(5);
    EXPECT_TRUE(counts().move_wanted);
    EXPECT_EQ(slot_.status(), OpenStatus::OPEN);
    const std::uint64_t reads = counts().reads;
    scan();
    EXPECT_EQ(counts().reads, reads + 1);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
