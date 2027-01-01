// The fail-safe table in the scan cycle (driver interface contract 8.13,
// 13.5; #287 slice 287-c2, D-272), on the test HAL with a clock the test
// moves: the rows of conformance test 37 the engine can show without a
// running `scada-io` (#107).

#include "channel_opener.h"
#include "helper_mailbox.h"
#include "scan_engine.h"

#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "fail_safe_log.h"
#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "scan_hosts.h"
#include "sim_transport.h"
#include "system_tags.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string_view>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::ControlRead;
using detail::FailSafeRecord;
using detail::FailSafeState;
using detail::Order;
using detail::OrderLink;
using detail::ScanChannel;
using detail::ScanEngine;
using test::compile_with;
using test::HalCompiled;
using test::RecordingTags;
using test::TestHal;
using test::TestLines;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t SECOND_NS = 1'000'000'000;
constexpr std::int64_t GRACE_NS = 60 * SECOND_NS;
constexpr std::int64_t RETRY_NS = 5 * SECOND_NS;  // failsafe_retry's default
constexpr std::uint32_t LAMP = 1;                 // d1's point
constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::uint32_t HORN = 2;  // d1's point, with `horn`
constexpr std::uint32_t HORN_LINE = 6;
constexpr std::size_t CAPACITY = 8;

// The test HAL's channel of io_tree, with the local defaults of 8.13.1
// written out (the fixture's file gives an output the remote ones):
// `on_shutdown: safe`, `on_control_loss: { safe, after: 0s }`, and
// `on_generation_change: hold`.
// With `horn`, a second output whose control-loss action is `hold`, so
// that an order and a fail-safe write can meet in one cycle.
std::string tree(const std::string& limits = "", bool horn = false) {
    const std::string horn_point =
        horn ? "          - { name: horn, access: rw, storage: volatile, "
               "address: { line: 6, direction: output, at_start: hold } }\n"
             : "";
    const std::string horn_output =
        horn ? "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.horn, no_feedback: true, on_shutdown: safe, "
               "on_control_loss: { action: hold }, "
               "on_generation_change: hold }\n"
             : "";
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, " +
               limits +
               "address: { line: 5, direction: output, at_start: hold } }\n" +
               horn_point) +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: safe, after: 0s }, "
           "on_generation_change: hold }\n" +
           horn_output;
}

using test::ControlHost;
using test::StepClock;

class ScanFailSafeTest : public ::testing::Test {
protected:
    void SetUp() override {
        set_up("");
        build(state_.get());
    }

    // The fixture over `tree(limits)`, the engine not yet built.
    void set_up(const std::string& limits, bool horn = false) {
        HalCompiled compiled = compile_with(hal_, tree(limits, horn));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get()).ok());
    }

    void build(HalChannelState* state) {
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state,
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made =
            ScanEngine::create(hal_, channels, clock_,
                               detail::FailSafeSettings{.grace_ns = GRACE_NS,
                                                        .journal_capacity = 64,
                                                        .budgets = budgets_});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // The grace ends at a first scan that reads the controller up.
    void seen_up() {
        host_.set(true, ControlRead::UP);
        engine().scan();
    }

    // An order of the lamp from `source`, as check 8 left it.
    [[nodiscard]] Order order(OrderList list, std::uint8_t source) {
        return order_of(LAMP, 0, list, source);
    }

    // An order of output `output`, whose target is point `point`.
    [[nodiscard]] Order order_of(std::uint32_t point, std::uint32_t output,
                                 OrderList list, std::uint8_t source) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = point;
        made.output = output;
        made.list = list;
        // The epoch check 8 read: the one the scan published last.
        made.epoch = link_.device(0).epoch();
        made.request.source = source;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10 * SECOND_NS;
        made.value.written = bool_value(list == OrderList::ON);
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

    [[nodiscard]] std::uint32_t safe_writes() const {
        return lines_.lines[LAMP_LINE].safe_writes;
    }
    [[nodiscard]] std::int64_t failsafe() const {
        return tags_.fail_safe(0, 0);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive, named as in the other scan fixtures
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    StepClock clock_;
    RecordingTags tags_;
    ControlHost host_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 1};
    std::unique_ptr<ScanEngine> engine_;
    detail::FailSafeBudgets* budgets_ = nullptr;
    std::uint64_t tickets_ = 0;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)

    [[nodiscard]] ScanEngine& engine() { return *engine_; }
    [[nodiscard]] CompiledConfig& config() { return config_; }
    // How often the command thread's eventfd was raised; read empty.
    [[nodiscard]] std::uint64_t wakes() const {
        std::uint64_t count = 0;
        return ::read(wake_.get(), &count, sizeof(count)) ==
                       static_cast<ssize_t>(sizeof(count))
                   ? count
                   : 0;
    }
};

// --- Control lost ----------------------------------------------------------

TEST_F(ScanFailSafeTest, ControlLostWritesTheSafeState) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    EXPECT_EQ(failsafe(), 0);  // written at the first cycle, NONE
    ASSERT_EQ(engine().fail_safe_rows(), 1U);
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    EXPECT_EQ(failsafe(), 1);  // APPLIED
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::APPLIED);
    EXPECT_EQ(engine().counts(0).safe_writes, 1U);
    // Not repeated once APPLIED.
    clock_.advance(100 * SECOND_NS);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
}

TEST_F(ScanFailSafeTest, TheSafeWriteSettlesTheTarget) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    // A rw target is settled on OK as an order's is (0.16): UNCERTAIN with
    // LOCAL_TIME, the value of the safe state.
    const RecordingTags::Written lamp = tags_.point(0, LAMP);
    EXPECT_EQ(lamp.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    EXPECT_EQ(lamp.value, 0);
    for (const auto& written : tags_.fail_safe_writes()) {
        EXPECT_TRUE(written.in_delivery);
    }
}

TEST_F(ScanFailSafeTest, NotInAutoNothingIsWritten) {
    seen_up();
    host_.set(false, ControlRead::DOWN);
    for (int cycle = 0; cycle < 5; ++cycle) {
        clock_.advance(SECOND_NS);
        engine().scan();
    }
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(failsafe(), 0);
}

TEST_F(ScanFailSafeTest, TheNoControlHostNeverLosesControl) {
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &config_.channels.at(0),
                    .state = state_.get(),
                    .tags = &tags_,
                    .link = &link_,
                    .host = &test::no_control()}};
    auto made = ScanEngine::create(hal_, channels, clock_,
                                   detail::FailSafeSettings{.grace_ns = 0});
    ASSERT_TRUE(made.ok());
    const std::unique_ptr<ScanEngine> engine = std::move(made).value();
    for (int cycle = 0; cycle < 3; ++cycle) {
        clock_.advance(GRACE_NS);
        engine->scan();
    }
    EXPECT_EQ(safe_writes(), 0U);
}

// The host is required (D-272): a channel without one is refused.
TEST_F(ScanFailSafeTest, AChannelWithoutAHostIsRefused) {
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &config_.channels.at(0),
                    .state = state_.get(),
                    .tags = &tags_,
                    .link = &link_,
                    .host = nullptr}};
    auto made = ScanEngine::create(hal_, channels, clock_,
                                   detail::FailSafeSettings{.grace_ns = 0});
    ASSERT_FALSE(made.ok());
    EXPECT_EQ(made.status().code(), StatusCode::INVALID_ARGUMENT);
}

// --- Superseding -------------------------------------------------------------

TEST_F(ScanFailSafeTest, AnOrderInTheSameCycleSupersedesTheSafeWrite) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    EXPECT_EQ(failsafe(), 0);
    // The order is not undone within its hold: the longer of `after` (0)
    // and the owner's heartbeat timeout, 3 s when the host does not know it
    // (D-276).
    clock_.advance(3 * SECOND_NS - 1);  // from the order's cycle
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    // Then control lost starts again, with no newer order (D-276).
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// The owner's heartbeat timeout reaches the table through the host's read
// (D-276; the C++ review of #374): a host that reports 500 ms bounds the
// hold at 500 ms, not at the 3 s taken when it is not known, nor at
// `after` (0 here).
TEST_F(ScanFailSafeTest, TheHostsHeartbeatTimeoutBoundsTheHold) {
    constexpr std::int64_t HEARTBEAT_NS = 500'000'000;  // 500 ms
    seen_up();
    host_.heartbeat_timeout(HEARTBEAT_NS);
    host_.set(true, ControlRead::DOWN);
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    EXPECT_EQ(safe_writes(), 0U);
    // Past `after`, within the owner's timeout: still held.
    clock_.advance(HEARTBEAT_NS - 1);  // from the order's cycle
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    // At the owner's timeout, long before 3 s: control lost starts again.
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// D-380: with the controller never read up, an AUTO order that is written
// ends the grace of its output; the safe write follows the order's hold.
TEST_F(ScanFailSafeTest, AWrittenAutoOrderEndsTheGrace) {
    host_.set(true, ControlRead::DOWN);
    engine().scan();
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_AUTO);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    clock_.advance(3 * SECOND_NS - 1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// An operator's order, and an AUTO order refused at its execution, leave
// the grace as it is (D-380).
TEST_F(ScanFailSafeTest, AnOperatorsOrRefusedOrderKeepsTheGrace) {
    host_.set(true, ControlRead::DOWN);
    engine().scan();
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    host_.allow(false);  // check 6 fails at execution
    Order refused = order(OrderList::ON, SCADA_SOURCE_AUTO);
    ASSERT_TRUE(link_.admit(refused));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    clock_.advance(GRACE_NS - 3);  // 1 ns before the grace has passed
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
}

TEST_F(ScanFailSafeTest, ARefusedAutoOrderDoesNotSupersede) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    host_.allow(false);  // check 6 fails at execution
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_AUTO);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_EQ(taken.front().status, SCADA_RESULT_NOT_AUTHORISED);
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 0U);
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(failsafe(), 1);
}

TEST_F(ScanFailSafeTest, AnOrderNotWrittenTakesTheSupersedingBack) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.failing_writes = 1;
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);  // superseded in this cycle
    clock_.advance(1);
    engine().scan();  // the order failed: control lost starts again
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(failsafe(), 1);
}

// The stop's claim took the order first: it was not written, so its
// superseding is taken back as for any order not written.
TEST_F(ScanFailSafeTest, AnOrderTheStopClaimedTakesTheSupersedingBack) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    ASSERT_TRUE(link_.stop_claim(lamp_on.cell, lamp_on.sequence));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 0U);
    EXPECT_EQ(safe_writes(), 0U);  // superseded in this cycle
    clock_.advance(1);
    engine().scan();  // never written: control lost starts again
    EXPECT_EQ(safe_writes(), 1U);
}

// --- Repeats ---------------------------------------------------------------

TEST_F(ScanFailSafeTest, RefusalsRepeatAfterTheRetryThenFail) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.refusing_writes = 10;
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(failsafe(), 2);  // PENDING
    clock_.advance(RETRY_NS - 1);
    engine().scan();
    EXPECT_EQ(lines_.refusing_writes, 9U);  // not before the retry
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(lines_.refusing_writes, 8U);
    clock_.advance(RETRY_NS);
    engine().scan();
    EXPECT_EQ(failsafe(), 3);  // FAILED at the third refusal
    EXPECT_EQ(engine().fail_safe_failures(), 1U);
    clock_.advance(100 * SECOND_NS);
    engine().scan();
    EXPECT_EQ(lines_.refusing_writes, 7U);  // no more writes
}

TEST_F(ScanFailSafeTest, AnUnknownMarksTheTargetBadAndStaysPending) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.unknown_writes = 1;
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(failsafe(), 2);
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::COMM_FAIL));
    // Repeated after the doubled interval, and then OK.
    clock_.advance(2 * RETRY_NS);
    engine().scan();
    EXPECT_EQ(failsafe(), 1);
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::UNCERTAIN);
}

TEST_F(ScanFailSafeTest, AFailedSetSafeStateIsNotWrittenAndRepeated) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.failing_safe = 1;
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(engine().counts(0).safe_failures, 1U);
    EXPECT_EQ(failsafe(), 2);
    // The read of the same cycle was OK: the device has returned, and the
    // write goes at once.
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(failsafe(), 1);
    EXPECT_EQ(safe_writes(), 1U);
}

// --- The device ------------------------------------------------------------

TEST_F(ScanFailSafeTest, AFailedReadHoldsTheWriteAndTheNextGoodOneSendsIt) {
    seen_up();
    lines_.failing_reads = 1;
    clock_.advance(1);
    engine().scan();  // the read fails: the device is not usable
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();  // not usable at evaluate: nothing sent
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(failsafe(), 2);
    clock_.advance(1);
    engine().scan();  // the good read returned it: sent at once
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(failsafe(), 1);
}

TEST_F(ScanFailSafeTest, AChannelNeverOpenedStaysPending) {
    build(nullptr);
    seen_up();
    host_.set(true, ControlRead::DOWN);
    for (int cycle = 0; cycle < 10; ++cycle) {
        clock_.advance(GRACE_NS);
        engine().scan();
    }
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(failsafe(), 2);
    EXPECT_EQ(engine().fail_safe_failures(), 0U);
}

TEST_F(ScanFailSafeTest, NotWrittenOnAUsableChannelIsADisagreement) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.unusable = true;
    clock_.advance(1);
    engine().scan();
    EXPECT_TRUE(engine().hal_disagrees(0));
    EXPECT_EQ(failsafe(), 2);
    lines_.unusable = false;
    clock_.advance(RETRY_NS);
    engine().scan();
    EXPECT_FALSE(engine().hal_disagrees(0));
    EXPECT_EQ(failsafe(), 1);
}

// --- The stop and the generation limit -------------------------------------

TEST_F(ScanFailSafeTest, TheStopSendsSafeAndRefusesOrders) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    engine().request_fail_safe_shutdown();
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(failsafe(), 1);
    Order lamp_on = order(OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(lamp_on));
    clock_.advance(1);
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    // ABORTED NOT_STARTED, as an order a stop ends (8.8; S1 of PR 358).
    EXPECT_EQ(taken.front().status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(taken.front().reason,
              static_cast<std::uint16_t>(Reason::NOT_STARTED));
    EXPECT_FALSE(taken.front().sent);
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 0U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

TEST_F(ScanFailSafeTest, TheGenerationLimitSendsAHoldOutputSafe) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    ASSERT_EQ(config_.channels.at(0)
                  .devices.at(0)
                  .outputs.at(0)
                  .fail_safe.on_generation_change,
              FailSafeAction::HOLD);
    engine().request_generation_limit();
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// The lamp with `on_generation_change: safe` (c71 of #136, D-367).
class ScanGenerationSafeTest : public ScanFailSafeTest {
protected:
    void SetUp() override {
        set_up("");
        config_.channels.at(0)
            .devices.at(0)
            .outputs.at(0)
            .fail_safe.on_generation_change = FailSafeAction::SAFE;
        build(state_.get());
    }
};

// `safe` holds while the change runs and goes safe only past its limit, as
// a `hold` output does (driver interface 8.13.2, G6).
TEST_F(ScanGenerationSafeTest, ASafeOutputHoldsUntilTheGenerationLimit) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    for (int cycle = 0; cycle < 30; ++cycle) {
        clock_.advance(SECOND_NS);
        engine().scan();
    }
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    engine().request_generation_limit();
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
}

// --- The write budget (D-272) ------------------------------------------------

// The lamp's target with `write_limits`: its fail-safe write needs a grant
// of its budget, which the test gives as the command thread would.
// --- Through a helper (13.1, 13.5; D-359)
// -------------------------------------

// The same channel placed on a helper: the test serves its mailbox, as
// the helper would, so that each step is deterministic.
class ScanHelperFailSafeTest : public ScanFailSafeTest {
protected:
    void SetUp() override { make(false); }
    // The engine over the channel on a helper; `horn` as tree()'s.
    void make(bool horn) {
        set_up("", horn);
        slot_.hand_over(state_.get(), true);
        // From here, a HAL call outside serve() is the scan's (D-359).
        lines_.forbid_calls = true;
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &slot_,
                        .mailbox = &mailbox_,
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made =
            ScanEngine::create(hal_, channels, clock_,
                               detail::FailSafeSettings{.grace_ns = GRACE_NS,
                                                        .journal_capacity = 64,
                                                        .budgets = budgets_});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }
    void TearDown() override { EXPECT_EQ(lines_.forbidden_calls, 0U); }
    // The helper's turn: the only HAL calls of the channel (D-359).
    bool serve() {
        lines_.forbid_calls = false;
        const bool served = detail::serve_request(hal_, config_.channels.at(0),
                                                  *state_, mailbox_, clock_);
        lines_.forbid_calls = true;
        return served;
    }
    // An order of `source` posted and written by the helper, and a scan once
    // its hold has passed. The caller serves what that scan posted.
    void writes_and_outlasts_its_hold(std::uint8_t source) {
        clock_.advance(1);
        engine().scan();
        Order lamp_on = order(OrderList::ON, source);
        ASSERT_TRUE(link_.admit(lamp_on));
        ASSERT_TRUE(serve());
        clock_.advance(1);
        engine().scan();  // the order posted
        ASSERT_TRUE(serve());
        clock_.advance(3 * SECOND_NS);
        engine().scan();
    }
    // Control lost: the row PENDING and its write posted to the helper.
    void write_out() {
        lines_.lines[LAMP_LINE].level = true;
        seen_up();
        ASSERT_TRUE(serve());
        host_.set(true, ControlRead::DOWN);
        clock_.advance(1);
        engine().scan();
    }
    // Served with the chip going away at write `write` of the call (the test
    // HAL's gone_at_write): true when the helper answered and made no read
    // after the call that answered GONE.
    [[nodiscard]] ::testing::AssertionResult served_gone_at(
        std::uint32_t write) {
        lines_.gone_at_write = write;
        int reads = 0;
        lines_.before_read = [&reads] { ++reads; };
        const bool served = serve();
        lines_.before_read = nullptr;
        if (!served) {
            return ::testing::AssertionFailure() << "nothing to serve";
        }
        if (reads != 0) {
            return ::testing::AssertionFailure() << "a read after the GONE";
        }
        return ::testing::AssertionSuccess();
    }
    // Ended by a GONE (13.5; D-406): counted once, the state given back
    // through the slot, the device CONNECTING.
    [[nodiscard]] ::testing::AssertionResult ended() {
        if (engine().counts(0).gone != 1U) {
            return ::testing::AssertionFailure() << "not ended once";
        }
        if (slot_.status() != detail::OpenStatus::GONE ||
            slot_.state() != nullptr) {
            return ::testing::AssertionFailure() << "not given back";
        }
        if (link_.device(0).state() != DeviceStatus::CONNECTING) {
            return ::testing::AssertionFailure() << "not CONNECTING";
        }
        return ::testing::AssertionSuccess();
    }
    // How many records of `event` the journal holds since the last look.
    std::ptrdiff_t records_of(detail::FailSafeEvent event) {
        const std::vector<detail::FailSafeEvent> events = journal();
        return std::count(events.begin(), events.end(), event);
    }
    // Every journal record's event since the last call.
    std::vector<detail::FailSafeEvent> journal() {
        std::vector<detail::FailSafeEvent> events;
        detail::FailSafeRecord record{};
        while (engine().take_fail_safe_record(record)) {
            events.push_back(record.event);
        }
        return events;
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): as above
    detail::ChannelSlot slot_;
    detail::HelperMailbox mailbox_{3, 3};
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

TEST_F(ScanHelperFailSafeTest, ControlLostWritesTheSafeStateThroughTheHelper) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();  // taken over; a read is out
    ASSERT_TRUE(serve());
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();  // the read applied; the row PENDING, its write posted
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    ASSERT_TRUE(serve());  // the helper writes the safe state
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    clock_.advance(1);
    engine().scan();  // its answer
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::APPLIED);
    EXPECT_EQ(failsafe(), 1);
    EXPECT_EQ(engine().counts(0).safe_writes, 1U);
}

// D-380 on a helper's channel: the order picked between two exchanges ends
// the grace there too, and an operator's does not.
TEST_F(ScanHelperFailSafeTest, OnlyAnAutoOrderEndsTheGrace) {
    host_.set(true, ControlRead::DOWN);
    engine().scan();  // taken over; a read is out
    ASSERT_TRUE(serve());
    writes_and_outlasts_its_hold(SCADA_SOURCE_OPERATOR);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 1U);
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::NONE);
    ASSERT_TRUE(serve());
    writes_and_outlasts_its_hold(SCADA_SOURCE_AUTO);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lines_.lines[LAMP_LINE].writes, 2U);
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    ASSERT_TRUE(serve());
    EXPECT_EQ(safe_writes(), 1U);
}

// A safe write out when its condition ends: its late answer settles no row
// and is journalled LATE_WRITE (D-359, the committee's ruling on the plan).
TEST_F(ScanHelperFailSafeTest, ASafeAnswerAfterItsConditionEndedIsALateWrite) {
    lines_.lines[LAMP_LINE].level = true;
    seen_up();
    ASSERT_TRUE(serve());
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();  // PENDING, the write posted
    (void)journal();
    host_.set(true, ControlRead::UP);
    clock_.advance(1);
    engine().scan();  // control back while the write is out: the row ends
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::NONE);
    ASSERT_TRUE(serve());  // the write lands all the same
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::NONE);
    const std::vector<detail::FailSafeEvent> events = journal();
    EXPECT_NE(std::find(events.begin(), events.end(),
                        detail::FailSafeEvent::LATE_WRITE),
              events.end());
    EXPECT_EQ(std::count(events.begin(), events.end(),
                         detail::FailSafeEvent::LATE_WRITE),
              1);
}

// A set_safe_state of the helper that answers GONE (13.5; D-406): the
// helper makes no further call in that request, and the scan, taking the
// answer, ends the channel: the slot GONE, the row PENDING as before (its
// write was never applied), no late write.
TEST_F(ScanHelperFailSafeTest, AGoneSafeWriteOfAHelperEndsTheChannel) {
    write_out();
    ASSERT_FALSE(HasFatalFailure());
    (void)journal();
    ASSERT_TRUE(served_gone_at(0));
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    clock_.advance(1);
    engine().scan();
    EXPECT_TRUE(ended());
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    EXPECT_EQ(records_of(detail::FailSafeEvent::LATE_WRITE), 0);
    // Nothing is posted while it is gone.
    clock_.advance(SECOND_NS);
    engine().scan();
    EXPECT_FALSE(mailbox_.in_flight());
}

// With the horn: two safe writes in one helper call at the generation
// limit (CS 13.5, G6).
class ScanHelperFailSafeHornTest : public ScanHelperFailSafeTest {
protected:
    void SetUp() override { make(true); }
};

// A FAILED set_safe_state of a helper keeps the result of each line (D-411),
// as one on the scan thread (AFailedSetSafeStateKeepsTheResultOfEachLine).
TEST_F(ScanHelperFailSafeHornTest, AFailedSafeCallKeepsTheResultOfEachLine) {
    seen_up();  // taken over; a read is out
    ASSERT_TRUE(serve());
    engine().request_fail_safe_shutdown();
    clock_.advance(1);
    engine().scan();  // the read applied; both safe writes posted
    lines_.failed_at_write = 1;
    ASSERT_TRUE(serve());
    clock_.advance(1);
    engine().scan();  // their results applied
    EXPECT_EQ(engine().counts(0).safe_failures, 1U);
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::APPLIED);
    EXPECT_EQ(engine().fail_safe_state(1), FailSafeState::PENDING);
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    EXPECT_EQ(tags_.point(0, HORN).quality, tag::Quality::BAD);
}

// The helper's set_safe_state goes away after the lamp's write (13.5;
// D-406): the lamp's OK is kept, so its row was APPLIED and, the channel
// gone, is PENDING again with one LEVEL_UNKNOWN record; the horn was never
// written and stays PENDING with none.
TEST_F(ScanHelperFailSafeHornTest, AGoneMidSafeWriteKeepsTheRowThatWent) {
    lines_.lines[LAMP_LINE].level = true;
    lines_.lines[HORN_LINE].level = true;
    seen_up();
    ASSERT_TRUE(serve());
    engine().request_generation_limit();
    clock_.advance(1);
    engine().scan();  // both rows PENDING, both writes posted
    ASSERT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    ASSERT_EQ(engine().fail_safe_state(1), FailSafeState::PENDING);
    (void)journal();
    lines_.gone_at_write = 1;
    ASSERT_TRUE(serve());
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    EXPECT_TRUE(lines_.lines[HORN_LINE].level);
    clock_.advance(1);
    engine().scan();
    ASSERT_TRUE(ended());
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    EXPECT_EQ(engine().fail_safe_state(1), FailSafeState::PENDING);
    EXPECT_EQ(records_of(detail::FailSafeEvent::LEVEL_UNKNOWN), 1);
}

// 107-f1b (DI 13.1, 0.38; D-359): a safe write out when the exchange
// stalls. The stall is a failed call: the row stays PENDING, no failed
// set_safe_state is counted, nothing is sent again while the helper is out,
// and the late answer is taken for what it says.
constexpr std::int64_t HELPER_STALL_NS =
    MAX_CALL_BOUND_NS + detail::HELPER_STALL_MARGIN_NS;

// The same, with the helper stalling while the lamp's safe write is out.
class ScanHelperStallTest : public ScanHelperFailSafeTest {
protected:
    // The helper out past its call bound plus 1 s: the stall.
    void stall() {
        clock_.advance(HELPER_STALL_NS);
        engine().scan();
    }
    // The row PENDING at each of `seconds` scans a second apart.
    ::testing::AssertionResult pending_for(int seconds) {
        for (int each = 0; each < seconds; ++each) {
            clock_.advance(SECOND_NS);
            engine().scan();
            if (engine().fail_safe_state(0) != FailSafeState::PENDING) {
                return ::testing::AssertionFailure()
                       << "not PENDING at " << each;
            }
        }
        return ::testing::AssertionSuccess();
    }
    // A stall with the write out whose late answer is a failed
    // set_safe_state and an OK read: the row PENDING, the write posted again.
    ::testing::AssertionResult failed_round() {
        stall();
        lines_.failing_safe = 1;
        if (!serve()) {
            return ::testing::AssertionFailure() << "nothing to serve";
        }
        clock_.advance(1);
        engine().scan();
        if (engine().fail_safe_state(0) != FailSafeState::PENDING) {
            return ::testing::AssertionFailure() << "not PENDING";
        }
        return ::testing::AssertionSuccess();
    }
    // Served and scanned 100 ms apart until the row is no longer PENDING,
    // at most `limit` times.
    FailSafeState settled_within(int limit) {
        for (int each = 0; each < limit && engine().fail_safe_state(0) ==
                                               FailSafeState::PENDING;
             ++each) {
            (void)serve();
            clock_.advance(SECOND_NS / 10);
            engine().scan();
        }
        return engine().fail_safe_state(0);
    }
    std::ptrdiff_t state_records() {
        const std::vector<detail::FailSafeEvent> events = journal();
        return std::count(events.begin(), events.end(),
                          detail::FailSafeEvent::STATE);
    }
};

TEST_F(ScanHelperStallTest, ASafeWriteOutAtAStallStaysPending) {
    write_out();
    (void)journal();
    stall();
    EXPECT_EQ(engine().counts(0).helper_stalls, 1U);
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_TRUE(pending_for(20));
    EXPECT_EQ(engine().counts(0).safe_failures, 0U);
    EXPECT_EQ(engine().fail_safe_failures(), 0U);
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(state_records(), 0);
    ASSERT_TRUE(serve());  // the write lands late, OK
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::APPLIED);
    EXPECT_FALSE(engine().counts(0).helper_stalled);
}

// Stalls are not refusals (8.13; D-359): four stalls in a row, each with the
// safe write out and its late answer a failed call, leave the row PENDING,
// where four refusals would pass `failsafe_max_refusals` (3) and end it
// FAILED.
TEST_F(ScanHelperStallTest, StallsCountNoRefusalTowardTheLimit) {
    write_out();
    int rounds = 0;
    while (rounds < 4 && failed_round()) {
        ++rounds;
    }
    EXPECT_EQ(rounds, 4);
    EXPECT_EQ(engine().counts(0).helper_stalls, 4U);
    EXPECT_EQ(engine().fail_safe_failures(), 0U);
    EXPECT_EQ(engine().counts(0).safe_failures, 4U);
}

TEST_F(ScanHelperStallTest, ALateRefusedSafeAnswerCountsAsARefusal) {
    write_out();
    stall();
    lines_.refusing_writes = 1;
    ASSERT_TRUE(serve());  // the late answer: REFUSED
    EXPECT_EQ(lines_.refusing_writes, 0U);
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::PENDING);
    EXPECT_EQ(engine().counts(0).safe_writes, 1U);
    // The read was OK: the device's return (D-253), so the write is sent
    // again after the back-off, and its OK applies the row.
    EXPECT_EQ(settled_within(40), FailSafeState::APPLIED);
    EXPECT_EQ(engine().fail_safe_failures(), 0U);
}

class ScanBudgetTest : public ScanFailSafeTest {
protected:
    void SetUp() override {
        set_up("write_limits: { max_per_day: 10 }, ");
        budgets_store_.emplace(config().channels);
        budgets_ = &*budgets_store_;
        build(state_.get());
        slot_ = budgets_store_->slot_of(0, 0, 0);
        ASSERT_NE(slot_, detail::NO_BUDGET);
    }
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): as above
    std::optional<detail::FailSafeBudgets> budgets_store_;
    std::uint32_t slot_ = detail::NO_BUDGET;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

TEST_F(ScanBudgetTest, ALimitedOutputWithoutABudgetIsRefused) {
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &config().channels.at(0),
                    .state = state_.get(),
                    .tags = &tags_,
                    .link = &link_,
                    .host = &host_}};
    EXPECT_EQ(ScanEngine::create(hal_, channels, clock_,
                                 detail::FailSafeSettings{.grace_ns = 0})
                  .status()
                  .code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST_F(ScanBudgetTest, TheWriteWaitsForItsGrantThenIsCounted) {
    seen_up();
    (void)wakes();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    // Asked for, not sent; the command thread is woken to grant it.
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(budgets_->state(slot_), detail::BudgetSlot::WANTED);
    EXPECT_EQ(failsafe(), 2);
    EXPECT_EQ(wakes(), 1U);
    clock_.advance(1);
    engine().scan();  // still waiting: asked once, no second wake
    EXPECT_EQ(wakes(), 0U);
    ASSERT_TRUE(budgets_->grant(slot_, 4321));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(failsafe(), 1);
    detail::BudgetUse use{};
    ASSERT_TRUE(budgets_->take_use(use));
    EXPECT_TRUE(use.sent);
    EXPECT_EQ(use.expiry_ns, 4321);
}

TEST_F(ScanBudgetTest, ASpentBudgetFailsTheRow) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    ASSERT_TRUE(budgets_->spend(slot_));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(failsafe(), 3);
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(engine().fail_safe_failures(), 1U);
    // FAILED is no longer trying: the spent slot is dropped for the next
    // condition.
    EXPECT_EQ(budgets_->state(slot_), detail::BudgetSlot::EMPTY);
}

TEST_F(ScanBudgetTest, AGrantUnusedAtTheEndOfTheConditionIsReturned) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    ASSERT_TRUE(budgets_->grant(slot_, 55));
    host_.set(true, ControlRead::UP);  // control is back before the write
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_EQ(budgets_->state(slot_), detail::BudgetSlot::EMPTY);
    detail::BudgetUse use{};
    ASSERT_TRUE(budgets_->take_use(use));
    EXPECT_FALSE(use.sent);
    EXPECT_EQ(use.expiry_ns, 55);
}

TEST_F(ScanBudgetTest, NotWrittenIsPostedAsNotSent) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.unusable = true;
    clock_.advance(1);
    engine().scan();
    ASSERT_TRUE(budgets_->grant(slot_, 66));
    clock_.advance(1);
    engine().scan();
    detail::BudgetUse use{};
    ASSERT_TRUE(budgets_->take_use(use));
    EXPECT_FALSE(use.sent);
    EXPECT_EQ(use.expiry_ns, 66);
}

// --- The journal -----------------------------------------------------------

TEST_F(ScanFailSafeTest, TheJournalHasTheChangesAndTheFirstWrite) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    std::vector<FailSafeRecord> records;
    FailSafeRecord record{};
    while (engine().take_fail_safe_record(record)) {
        records.push_back(record);
    }
    ASSERT_EQ(records.size(), 3U);  // NONE→PENDING, first write, →APPLIED
    EXPECT_EQ(records[0].to, FailSafeState::PENDING);
    EXPECT_EQ(records[1].event, detail::FailSafeEvent::FIRST_WRITE);
    EXPECT_EQ(records[2].to, FailSafeState::APPLIED);
    EXPECT_EQ(engine().safe_unjournalled(), 0U);
    EXPECT_EQ(engine().fail_safe_place(0).output, 0U);
}

// Two outputs, so that an order of one and a fail-safe write of the other
// meet in one cycle.
class ScanTwoOutputsTest : public ScanFailSafeTest {
protected:
    void SetUp() override {
        set_up("", true);
        build(state_.get());
    }
};

// 13.5's order: `set_safe_state` before `write_outputs` in a cycle.
TEST_F(ScanTwoOutputsTest, TheSafeWritesGoBeforeTheOrders) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    Order horn_on = order_of(HORN, 1, OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(horn_on));
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(lines_.lines[HORN_LINE].writes, 1U);
    EXPECT_GT(lines_.last_safe_call, 0U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_write_call);
}

// A failed set_safe_state keeps the result of each line (D-411): the row
// whose line was written is APPLIED and not written again, the one whose
// line is not known stays PENDING, counted as a refusal, and is repeated.
TEST_F(ScanTwoOutputsTest, AFailedSetSafeStateKeepsTheResultOfEachLine) {
    seen_up();
    engine().request_fail_safe_shutdown();
    lines_.failed_at_write = 1;
    clock_.advance(1);
    engine().scan();
    EXPECT_EQ(engine().counts(0).safe_failures, 1U);
    EXPECT_EQ(engine().fail_safe_state(0), FailSafeState::APPLIED);
    EXPECT_EQ(engine().fail_safe_state(1), FailSafeState::PENDING);
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    EXPECT_EQ(tags_.point(0, HORN).quality, tag::Quality::BAD);
    clock_.advance(2 * RETRY_NS);
    engine().scan();
    EXPECT_EQ(engine().fail_safe_state(1), FailSafeState::APPLIED);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_EQ(safe_writes(), 1U);  // the lamp's, once
}

// A failed `write_outputs` makes the device unusable until a read
// succeeds; that read is its return, and a PENDING row is sent at once,
// not at its retry.
TEST_F(ScanTwoOutputsTest, AFailedWriteOutputsThenAGoodReadSendsAtOnce) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.refusing_writes = 1;
    clock_.advance(1);
    engine().scan();
    ASSERT_EQ(engine().counts(0).safe_writes, 1U);  // refused
    ASSERT_EQ(failsafe(), 2);  // PENDING, repeated after the retry
    lines_.failing_writes = 1;
    Order horn_on = order_of(HORN, 1, OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(horn_on));
    clock_.advance(1);
    engine().scan();  // write_outputs fails; the read after it succeeds
    EXPECT_EQ(engine().counts(0).safe_writes, 1U);
    clock_.advance(1);
    engine().scan();  // well before the retry
    EXPECT_EQ(engine().counts(0).safe_writes, 2U);
    EXPECT_EQ(safe_writes(), 1U);  // and OK this time
}

// The asymmetry of DI 0.36 (13.5; D-344, the committee's ruling of
// 2026-12-23 on #518), with the lamp's control lost while the device's
// reads fail.
class ScanDemotedTest : public ScanTwoOutputsTest {
protected:
    // `failing` reads fail from the next scan on: the first makes the
    // device DEMOTED and unusable, then control is lost and the others
    // fail too. Every failing scan is run.
    void fail_then_lose_control(std::uint32_t failing) {
        seen_up();
        lines_.failing_reads = failing;
        step();  // the read fails: DEMOTED, not usable
        host_.set(true, ControlRead::DOWN);
        for (std::uint32_t cycle = 1; cycle < failing; ++cycle) {
            step();
        }
    }

    // One scan, `by_ns` later.
    void step(std::int64_t by_ns = 1) {
        clock_.advance(by_ns);
        engine().scan();
    }

    // The device DEMOTED, `sent` safe writes, `refusals_left` refusals of
    // the test HAL not yet used, and the lamp's `<output>.failsafe` `shown`.
    ::testing::AssertionResult demoted_with(std::uint64_t sent,
                                            std::uint32_t refusals_left,
                                            std::int64_t shown) {
        const bool right = link_.device(0).state() == DeviceStatus::DEMOTED &&
                           engine().counts(0).safe_writes == sent &&
                           lines_.refusing_writes == refusals_left &&
                           failsafe() == shown;
        if (right) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "state " << static_cast<int>(link_.device(0).state())
               << ", safe writes " << engine().counts(0).safe_writes
               << ", refusals left " << lines_.refusing_writes << ", failsafe "
               << failsafe();
    }

    // The one outcome posted: `order` refused DEVICE_UNAVAILABLE, nothing
    // sent and its line not written.
    ::testing::AssertionResult refused_unavailable(const Order& order) {
        const std::vector<detail::Outcome> taken = outcomes();
        const bool right =
            taken.size() == 1 && taken[0].ticket == order.ticket &&
            taken[0].reason ==
                static_cast<std::uint16_t>(Reason::DEVICE_UNAVAILABLE) &&
            !taken[0].sent && lines_.lines[HORN_LINE].writes == 0;
        if (right) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << taken.size() << " outcomes";
    }

    // Every journal record taken.
    [[nodiscard]] std::vector<FailSafeRecord> journal() {
        std::vector<FailSafeRecord> records;
        FailSafeRecord record{};
        while (engine().take_fail_safe_record(record)) {
            records.push_back(record);
        }
        return records;
    }
};

// While the reads fail, a due fail-safe write waits, PENDING, with no write
// and no refusal counted. The first OK read is the device's return
// (D-253); its cycle's fail-safe step came before that read, so the write
// goes out in the next cycle, the first that begins usable, although the
// device is still DEMOTED, while an operator order in that same cycle is
// refused DEVICE_UNAVAILABLE.
TEST_F(ScanDemotedTest, TheSafeWriteGoesInTheCycleAfterTheFirstOkRead) {
    lines_.refusing_writes = 2;
    fail_then_lose_control(3);
    EXPECT_TRUE(demoted_with(0, 2, 2));  // nothing sent or refused; PENDING
    step();  // the first OK read: the device's return
    EXPECT_TRUE(demoted_with(0, 2, 2));
    Order horn_on = order_of(HORN, 1, OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(horn_on));
    step();                              // the first cycle that begins usable
    EXPECT_TRUE(demoted_with(1, 1, 2));  // sent, and refused
    EXPECT_TRUE(refused_unavailable(horn_on));
}

// The refusals of those writes count toward failsafe_max_refusals (3) as
// any other's: two leave the row PENDING, not FAILED, repeated with the
// back-off, and the next OK write applies it.
TEST_F(ScanDemotedTest, ItsRefusalsCountAndAnOkWriteAppliesIt) {
    lines_.refusing_writes = 2;
    fail_then_lose_control(3);
    step();          // the first OK read
    step();          // sent, refused: 1 of 3
    step(RETRY_NS);  // refused again: 2 of 3
    EXPECT_TRUE(demoted_with(2, 0, 2));
    step(2 * RETRY_NS);
    EXPECT_EQ(failsafe(), 1);  // APPLIED
    EXPECT_EQ(safe_writes(), 1U);
    EXPECT_EQ(engine().fail_safe_failures(), 0U);
}

// The asymmetry holds for a failed write_outputs too (D-344, D-353): the
// device is DEMOTED, but the read of the same cycle was OK, which is its
// return (D-253), so a safe write due goes out at the next cycle while an
// order is refused.
TEST_F(ScanDemotedTest, AfterAFailedWriteTheSafeWriteGoesAndAnOrderIsRefused) {
    seen_up();
    lines_.failing_writes = 1;
    Order horn_on = order_of(HORN, 1, OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(horn_on));
    step();  // the write fails, the read answers
    ASSERT_EQ(outcomes().size(), 1U);
    EXPECT_TRUE(demoted_with(0, 0, 0));
    host_.set(true, ControlRead::DOWN);
    Order again = order_of(HORN, 1, OrderList::ON, SCADA_SOURCE_OPERATOR);
    ASSERT_TRUE(link_.admit(again));
    step();
    EXPECT_TRUE(demoted_with(1, 0, 1));  // sent and APPLIED, still DEMOTED
    EXPECT_TRUE(refused_unavailable(again));
}

// A fail-safe write is counted as any write is (11.1; D-355).
TEST_F(ScanDemotedTest, ASafeWriteIsCounted) {
    seen_up();
    const detail::LocalChannel* const local = engine().local(0);
    ASSERT_NE(local, nullptr);
    const DeviceCounts& counts = local->devices.at(0).counts;
    ASSERT_EQ(counts.requests, 1U);
    lines_.refusing_writes = 1;
    host_.set(true, ControlRead::DOWN);
    step();
    EXPECT_EQ(counts.requests, 3U);  // the safe write and the read
    EXPECT_EQ(counts.errors, 1U);    // refused
}

// D-334: what the configuration disables has no row, so nothing is written,
// shown or waited for, whatever condition holds; the rows of the devices
// beside it are their own.
TEST_F(ScanFailSafeTest, ADisabledDeviceHasNoRow) {
    config().channels.at(0).devices.at(0).enabled = false;
    build(state_.get());
    EXPECT_EQ(engine().fail_safe_rows(), 0U);
    host_.set(true, ControlRead::DOWN);
    clock_.advance(GRACE_NS + SECOND_NS);
    engine().scan();
    const std::uint64_t stop = engine().request_fail_safe_shutdown();
    engine().scan();
    EXPECT_TRUE(engine().stop_done(stop));
    EXPECT_EQ(safe_writes(), 0U);
    EXPECT_TRUE(tags_.fail_safe_writes().empty());
}

TEST_F(ScanFailSafeTest, ADisabledChannelHasNoRow) {
    config().channels.at(0).enabled = false;
    build(nullptr);
    EXPECT_EQ(engine().fail_safe_rows(), 0U);
}

// The same write's journal: PENDING, the first write, and APPLIED only
// after the OK write, all while the device is DEMOTED.
TEST_F(ScanDemotedTest, TheSafeWriteOfADemotedDeviceIsJournalled) {
    fail_then_lose_control(2);
    step();  // the first OK read
    step();  // sent, OK
    ASSERT_EQ(link_.device(0).state(), DeviceStatus::DEMOTED);
    const std::vector<FailSafeRecord> records = journal();
    ASSERT_EQ(records.size(), 3U);  // NONE→PENDING, first write, →APPLIED
    EXPECT_EQ(records[0].to, FailSafeState::PENDING);
    EXPECT_EQ(records[1].event, detail::FailSafeEvent::FIRST_WRITE);
    EXPECT_EQ(records[2].to, FailSafeState::APPLIED);
    EXPECT_EQ(safe_writes(), 1U);
}

// --- The journal to the log (8.13.5; D-274) --------------------------------

class LogLines {
public:
    void add(std::string line) {
        const std::scoped_lock lock(mutex_);
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> snapshot() {
        const std::scoped_lock lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

class LogLinesSink final : public LogSink {
public:
    explicit LogLinesSink(LogLines& lines) : lines_(&lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        // The level first, as the journal's PRIORITY number.
        std::string line = "L" +
                           std::to_string(static_cast<int>(record.level)) +
                           "|" + std::string(record.message);
        for (const LogField& field : record.fields) {
            line.append("|").append(field.key).append("=").append(field.value);
        }
        lines_->add(std::move(line));
        return {};
    }

private:
    LogLines* lines_;
};

// Shut until `open`.
class Gate {
public:
    void open() {
        {
            const std::scoped_lock lock(mutex_);
            open_ = true;
        }
        opened_.notify_all();
    }
    void pass() {
        std::unique_lock lock(mutex_);
        opened_.wait(lock, [this] { return open_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable opened_;
    bool open_ = false;
};

// LogLinesSink behind a gate: until it opens the logger's thread, and so
// its queues, stand still.
class GatedSink final : public LogSink {
public:
    GatedSink(LogLines& lines, Gate& gate) : sink_(lines), gate_(&gate) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        gate_->pass();
        return sink_.write(record);
    }

private:
    LogLinesSink sink_;
    Gate* gate_;
};

std::size_t lines_with(const std::vector<std::string>& lines,
                       std::string_view part) {
    std::size_t count = 0;
    for (const std::string& line : lines) {
        if (line.find(part) != std::string::npos) {
            ++count;
        }
    }
    return count;
}

class FailSafeLogTest : public ScanFailSafeTest {
protected:
    void SetUp() override {
        ScanFailSafeTest::SetUp();
        Result<Logger> made =
            Logger::create(std::make_unique<LogLinesSink>(log_lines_),
                           {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(64);
        ASSERT_TRUE(queue.ok());
        Result<std::unique_ptr<detail::FailSafeLog>> log =
            detail::FailSafeLog::create(engine(), clock_);
        ASSERT_TRUE(log.ok());
        log_ = std::move(log).value();
        log_->set_log(queue.value());
    }

    std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(std::chrono::seconds(30)).ok());
        return log_lines_.snapshot();
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): as above
    LogLines log_lines_;
    std::unique_ptr<Logger> logger_;
    std::unique_ptr<detail::FailSafeLog> log_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// Control lost: the first write and the change to APPLIED each become one
// `io-failsafe` record, with the condition and the control read; the
// journal is empty after the drain.
TEST_F(FailSafeLogTest, EachJournalRecordBecomesOneLogRecord) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    ASSERT_EQ(failsafe(), 1);
    const std::size_t taken = log_->drain(engine());
    EXPECT_GE(taken, 2U);
    FailSafeRecord left{};
    EXPECT_FALSE(engine().take_fail_safe_record(left));
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines,
                         "io-failsafe|OUTPUT=lamp_cmd|EVENT=first_"
                         "write|CONDITION=control_lost|CONTROL=down"),
              1U);
    EXPECT_EQ(lines_with(lines,
                         "|EVENT=state|CONDITION=control_lost|"
                         "FROM=pending|TO=applied|CONTROL=down"),
              1U);
    EXPECT_EQ(lines_with(lines, "io-failsafe|"), taken);
}

// A row that reaches FAILED is logged at the level of a failure, with TO
// failed (8.13.3; refusals past max_refusals).
TEST_F(FailSafeLogTest, ARowReachingFailedIsLogged) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.refusing_writes = 1000;
    for (int cycle = 0; cycle < 20 && failsafe() != 3; ++cycle) {
        clock_.advance(detail::FAILSAFE_MAX_INTERVAL_NS);
        engine().scan();
    }
    ASSERT_EQ(failsafe(), 3);
    (void)log_->drain(engine());
    // At ERROR (3): the journal's PRIORITY number.
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines, "|TO=failed"), 1U);
    EXPECT_EQ(lines_with(lines, "L3|output's fail-safe state changed|"), 1U);
}

// A row whose channel went away (13.5; D-351): one WARNING record with
// EVENT level_unknown, FROM applied and TO pending.
TEST_F(FailSafeLogTest, ALevelNoLongerKnownIsAWarningWithItsChange) {
    log_->record(
        engine(),
        FailSafeRecord{.mono_ns = 7,
                       .row = 0,
                       .event = detail::FailSafeEvent::LEVEL_UNKNOWN,
                       .from = detail::FailSafeState::APPLIED,
                       .to = detail::FailSafeState::PENDING,
                       .condition = detail::FailSafeCondition::CONTROL_LOST,
                       .control = ControlRead::DOWN});
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines,
                         "io-failsafe|OUTPUT=lamp_cmd|EVENT=level_unknown|"
                         "CONDITION=control_lost|FROM=applied|TO=pending|"
                         "CONTROL=down|MONO_NS=7"),
              1U);
    // At WARNING (4).
    EXPECT_EQ(lines_with(lines, "L4|output's channel went away"), 1U);
}

// The reopen's fail-safe action taken (D-351): one NOTICE record with
// EVENT reopen, FROM pending and TO applied.
TEST_F(FailSafeLogTest, AnActionTakenByAReopenIsANoticeWithItsChange) {
    log_->record(
        engine(),
        FailSafeRecord{.mono_ns = 9,
                       .row = 0,
                       .event = detail::FailSafeEvent::REOPEN,
                       .from = detail::FailSafeState::PENDING,
                       .to = detail::FailSafeState::APPLIED,
                       .condition = detail::FailSafeCondition::CONTROL_LOST,
                       .control = ControlRead::DOWN});
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines,
                         "io-failsafe|OUTPUT=lamp_cmd|EVENT=reopen|"
                         "CONDITION=control_lost|FROM=pending|TO=applied|"
                         "CONTROL=down|MONO_NS=9"),
              1U);
    EXPECT_EQ(lines_with(lines, "L5|output's level set by the reopen: "), 1U);
}

// The same record for an output in normal control (#640, D-399).
TEST_F(FailSafeLogTest, AReopenInNormalControlIsANoticeFromNoneToNone) {
    log_->record(
        engine(),
        FailSafeRecord{
            .mono_ns = 11, .row = 0, .event = detail::FailSafeEvent::REOPEN});
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines,
                         "L5|output's level set by the reopen: its channel's "
                         "open requested it at its safe value|"
                         "MESSAGE_ID=io-failsafe|OUTPUT=lamp_cmd|EVENT=reopen|"
                         "CONDITION=none|FROM=none|TO=none|MONO_NS=11"),
              1U);
}

// A burst of journal records larger than the log queue (D-399): each look
// takes what the queue has room for, the rest waits in the ring.
class FailSafeBurstTest : public FailSafeLogTest {
protected:
    static constexpr std::size_t RING = 4096;
    static constexpr std::size_t BURST = 1500;  // more than the queue
    static constexpr std::size_t QUEUE = 1024;  // the main thread's

    // The log over a queue of `capacity`, the engine over a ring of RING,
    // which holds at least BURST records.
    void burst(std::size_t capacity) {
        Result<Logger> made =
            Logger::create(std::make_unique<GatedSink>(log_lines_, gate_),
                           {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(capacity);
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto engine = ScanEngine::create(
            hal_, channels, clock_,
            detail::FailSafeSettings{.grace_ns = GRACE_NS,
                                     .journal_capacity = RING});
        ASSERT_TRUE(engine.ok());
        engine_ = std::move(engine).value();
        log_->set_log(queue_);
        // A control loss and its end journal four records.
        for (std::size_t made_so_far = 0; made_so_far < BURST;
             made_so_far += 4) {
            seen_up();
            host_.set(true, ControlRead::DOWN);
            clock_.advance(1);
            this->engine().scan();
        }
        ASSERT_EQ(this->engine().safe_unjournalled(), 0U);
    }
    void TearDown() override { gate_.open(); }

    struct Looks {
        std::size_t taken = 0;  // by all looks
        std::size_t most = 0;   // by one look
        std::size_t looks = 0;  // that took any
        bool flushed = true;    // each time, within its limit
    };
    // What `times` looks take, the queue not written out between them.
    std::size_t look_times(int times) {
        std::size_t taken = 0;
        for (int look = 0; look < times; ++look) {
            taken += log_->drain(engine());
        }
        return taken;
    }
    // Looks until one takes nothing, the queue written out before each.
    Looks look_until_empty() {
        Looks all;
        for (;;) {
            all.flushed =
                all.flushed && logger_->flush(std::chrono::seconds(30)).ok();
            const std::size_t now = log_->drain(engine());
            if (now == 0 || !all.flushed) {
                return all;
            }
            all.taken += now;
            all.most = std::max(all.most, now);
            ++all.looks;
        }
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): as above
    Gate gate_;
    std::shared_ptr<LogQueue> queue_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

TEST_F(FailSafeBurstTest, ABurstLargerThanTheQueueTakesSeveralLooks) {
    burst(QUEUE);
    ASSERT_FALSE(HasFatalFailure());
    gate_.open();
    const Looks all = look_until_empty();
    ASSERT_TRUE(all.flushed);
    // Half the queue: the main thread's other records keep their room.
    EXPECT_LE(all.most, QUEUE / 2);
    EXPECT_GE(all.taken, BURST - 4);
    EXPECT_GT(all.looks, 2U);
    EXPECT_EQ(queue_->dropped(), 0U);
    EXPECT_EQ(lines_with(logged(), "io-failsafe|"), all.taken);
}

// The queue stands still: the looks fill it and no more, and what waits is
// logged once it moves again. The ring's own losses are not marked logged.
TEST_F(FailSafeBurstTest, AQueueThatStandsStillLosesNothing) {
    burst(16);
    ASSERT_FALSE(HasFatalFailure());
    std::size_t taken = look_times(50);
    EXPECT_LT(taken, BURST / 2);
    EXPECT_EQ(queue_->dropped(), 0U);
    gate_.open();
    const Looks rest = look_until_empty();
    ASSERT_TRUE(rest.flushed);
    taken += rest.taken;
    EXPECT_GE(taken, BURST - 4);
    EXPECT_EQ(queue_->dropped(), 0U);
    EXPECT_EQ(lines_with(logged(), "io-failsafe|"), taken);
}

// The last look takes every record and waits for room, but only for 100 ms
// in all: the lines are released after it. Here the queue stands still, so
// the rest is dropped, and counted: by the queue, and in the logger's own
// record of the drop.
TEST_F(FailSafeBurstTest, TheLastLookWaitsForRoomAndGivesUp) {
    burst(16);
    ASSERT_FALSE(HasFatalFailure());
    const auto start = std::chrono::steady_clock::now();
    const std::size_t taken = log_->drain_last(engine());
    EXPECT_GE(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(100));
    EXPECT_GE(taken, BURST - 4);
    FailSafeRecord left{};
    EXPECT_FALSE(engine().take_fail_safe_record(left));
    EXPECT_GT(queue_->dropped(), 0U);
    gate_.open();
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines, "io-failsafe|") + queue_->dropped(), taken);
    EXPECT_EQ(
        lines_with(lines, "log records dropped: the queue was full|DROPPED=" +
                              std::to_string(queue_->dropped())),
        1U);
}

// The journal's lost records are logged once per growth, with the total.
TEST_F(FailSafeLogTest, LostJournalRecordsAreLoggedOncePerGrowth) {
    const std::array<ScanChannel, 1> channels{
        ScanChannel{.compiled = &config_.channels.at(0),
                    .state = state_.get(),
                    .tags = &tags_,
                    .link = &link_,
                    .host = &host_}};
    auto made = ScanEngine::create(
        hal_, channels, clock_,
        detail::FailSafeSettings{.grace_ns = GRACE_NS, .journal_capacity = 1});
    ASSERT_TRUE(made.ok());
    engine_ = std::move(made).value();
    seen_up();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine().scan();
    ASSERT_GT(engine().safe_unjournalled(), 0U);
    (void)log_->drain(engine());
    (void)log_->drain(engine());  // no growth: no second record
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(
        lines_with(lines, "io-failsafe-unjournalled|COUNT=" +
                              std::to_string(engine().safe_unjournalled())),
        1U);
}

// A HAL disagreement is logged once when it starts and once when it ends
// (the SCADA ruling on PR 349; D-272), not at every drain.
TEST_F(FailSafeLogTest, AHalDisagreementIsLoggedAtItsStartAndItsEnd) {
    seen_up();
    host_.set(true, ControlRead::DOWN);
    lines_.unusable = true;
    clock_.advance(1);
    engine().scan();
    ASSERT_TRUE(engine().hal_disagrees(0));
    (void)log_->drain(engine());
    (void)log_->drain(engine());
    lines_.unusable = false;
    clock_.advance(RETRY_NS);
    engine().scan();
    ASSERT_FALSE(engine().hal_disagrees(0));
    (void)log_->drain(engine());
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(lines_with(lines, "io-hal-disagrees|CHANNEL=c1|STATE=start"), 1U);
    EXPECT_EQ(lines_with(lines, "io-hal-disagrees|CHANNEL=c1|STATE=end"), 1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
