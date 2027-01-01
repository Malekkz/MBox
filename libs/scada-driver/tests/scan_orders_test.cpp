// The orders of local outputs on the scan thread (driver interface contract
// 8.8, 13.2, 13.3, 13.5, 0.16; #287, D-265), through a real OrderLink and
// the test HAL: each HAL result's answer, the target's tag, the checks right
// before write_outputs, the claim, two orders of one line, and the one wake
// of the command thread per cycle. Review by a person: command handling.

#include "scan_engine.h"

#include "command_link.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "system_tags.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::NO_OUTPUT;
using detail::Order;
using detail::OrderLink;
using detail::OrderWake;
using detail::ScanChannel;
using detail::ScanEngine;
using detail::ScanOrderHost;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::size_t CAPACITY = 4;
// The points of d1 by index: `button` 0, `lamp` 1 (rw, line 5), `valve` 2
// (wo, line 6).
constexpr std::uint32_t LAMP = 1;
constexpr std::uint32_t VALVE = 2;
// d2's `fan`.
constexpr std::uint32_t FAN = 1;

// d1: input `button` (line 3), rw output `lamp` (line 5), wo output `valve`
// (line 6); d2: input `sensor` (line 7), rw output `fan` (line 8).
std::string tree() {
    return one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n"
               "          - { name: valve, type: BOOL, access: wo, storage: "
               "volatile, address: { line: 6, direction: output, at_start: "
               "hold } }\n") +
           "      - name: d2\n"
           "        unit_id: 2\n"
           "        points:\n"
           "          - { name: sensor, address: { line: 7, direction: input "
           "} }\n"
           "          - { name: fan, access: rw, storage: volatile, address: "
           "{ line: 8, direction: output, at_start: hold } }\n"
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true }\n"
           "  - { name: valve_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.valve, no_feedback: true }\n"
           "  - { name: fan_cmd, area: a, safe_state: off, kind: single, "
           "target: d2.fan, no_feedback: true }\n";
}

void expect_answer(const detail::Outcome& outcome, std::uint8_t status,
                   Reason reason) {
    EXPECT_EQ(outcome.status, status);
    EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(reason));
    EXPECT_FALSE(outcome.sent);
}

// REJECTED COMM_FAIL, nothing sent: NOT_WRITTEN's answer (13.5).
void expect_not_written(const detail::Outcome& outcome) {
    EXPECT_EQ(outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(outcome.sent);
}

class Host final : public ScanOrderHost {
public:
    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t /*device*/, std::uint32_t /*output*/) noexcept override {
        ++asked_;
        return allowed_;
    }
    // No AUTO and no controller: these tests have no fail-safe condition.
    SCADA_RT void fail_safe_read(std::uint32_t /*device*/,
                                 std::uint32_t /*output*/, std::int64_t /*now*/,
                                 detail::FailSafeRead& out) noexcept override {
        out = detail::FailSafeRead{};
    }
    void allow(bool allowed) noexcept { allowed_ = allowed; }
    [[nodiscard]] int asked() const noexcept { return asked_; }

private:
    bool allowed_ = true;
    int asked_ = 0;
};

// Tags that take, as soon as a delivery's answers are posted, what the
// command thread could take then, and the state it would read with it.
class AnswerWatch final : public TagSink {
public:
    explicit AnswerWatch(OrderLink& link) : link_(&link) {}
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}
    SCADA_RT void delivery_ends() noexcept override {
        detail::Outcome outcome{};
        while (link_->take_outcome(outcome)) {
            ++answers_;
            state_ = link_->device(0).state();
        }
    }
    [[nodiscard]] int answers() const noexcept { return answers_; }
    // The first device's state at the last answer.
    [[nodiscard]] DeviceStatus state() const noexcept { return state_; }

private:
    OrderLink* link_;
    int answers_ = 0;
    DeviceStatus state_ = DeviceStatus::CONNECTING;
};

class ScanOrdersTest : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, tree());
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        ASSERT_TRUE(wake_.valid());
        // As the driver opens a scanned channel's link (D-335).
        ASSERT_TRUE(link_.open(wake_.get(), OrderWake::POLLED).ok());
        build(state_.get());
    }

    // The engine over the channel, open (`state`) or not (null).
    void build(HalChannelState* state) { build(state, tags_); }
    void build(HalChannelState* state, TagSink& tags) {
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state,
                        .tags = &tags,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // The engine over two channels of the same configuration, each with its
    // own link to the one command eventfd: the first link, and `second`.
    void build_two(OrderLink& second) {
        ASSERT_TRUE(second.open(wake_.get(), OrderWake::POLLED).ok());
        const std::array<ScanChannel, 2> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_},
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .link = &second,
                        .host = &host_}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // The index into d1's outputs of the output that targets `point`.
    [[nodiscard]] std::uint32_t output_of(std::uint32_t point) const {
        const auto& outputs = config_.channels.at(0).devices.at(0).outputs;
        for (std::uint32_t index = 0; index < outputs.size(); ++index) {
            if (outputs[index].point == point) {
                return index;
            }
        }
        ADD_FAILURE() << "no output targets point " << point;
        return 0;
    }

    // An operator order of d1's output that targets `point`, as check 8
    // left it: the device's epoch, an expiry 10 s ahead.
    [[nodiscard]] Order order(std::uint32_t point, OrderList list) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = point;
        made.output = output_of(point);
        made.list = list;
        // The epoch check 8 read: the one the scan published last.
        made.epoch = link().device(0).epoch();
        made.request.source = SCADA_SOURCE_OPERATOR;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10'000'000'000;
        made.value.written = bool_value(list == OrderList::ON);
        return made;
    }

    // A READ_NOW of `device`'s point `point`, as the command core queues it.
    [[nodiscard]] Order read_now(std::uint32_t device, std::uint32_t point) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = device;
        made.point = point;
        made.output = NO_OUTPUT;
        if (device < link_.devices()) {
            made.epoch = link_.device(device).epoch();
        }
        made.request.operation = SCADA_OP_READ_NOW;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10'000'000'000;
        return made;
    }

    // Admits `order` and scans once: its outcome.
    [[nodiscard]] detail::Outcome outcome_of_one(Order order) {
        EXPECT_TRUE(link_.admit(order));
        const detail::Outcome outcome = one_outcome();
        EXPECT_EQ(outcome.ticket, order.ticket);
        return outcome;
    }

    void admit(Order& order) { ASSERT_TRUE(link_.admit(order)); }

    // Every outcome posted since the last call.
    [[nodiscard]] std::vector<detail::Outcome> outcomes() {
        std::vector<detail::Outcome> taken;
        detail::Outcome outcome{};
        while (link_.take_outcome(outcome)) {
            taken.push_back(outcome);
        }
        return taken;
    }

    // How many times the command thread's eventfd was raised since the
    // last call: its counter, read empty.
    [[nodiscard]] std::uint64_t wakes() const {
        std::uint64_t count = 0;
        return ::read(wake_.get(), &count, sizeof(count)) ==
                       static_cast<ssize_t>(sizeof(count))
                   ? count
                   : 0;
    }

    // One scan, then the one outcome it posted.
    [[nodiscard]] detail::Outcome one_outcome() {
        engine().scan();
        const std::vector<detail::Outcome> taken = outcomes();
        EXPECT_EQ(taken.size(), 1U);
        return taken.empty() ? detail::Outcome{} : taken.front();
    }

    // The compiled channel; a change is seen by the next `build`.
    [[nodiscard]] CompiledChannel& channel() { return config_.channels.at(0); }
    [[nodiscard]] HalChannelState* state() { return state_.get(); }
    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] RecordingTags& tags() { return tags_; }
    [[nodiscard]] ScanEngine& engine() { return *engine_; }
    [[nodiscard]] OrderLink& link() { return link_; }
    [[nodiscard]] Host& host() { return host_; }
    [[nodiscard]] int wake_fd() const { return wake_.get(); }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    SystemClock clock_;
    RecordingTags tags_;
    Host host_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 2};
    std::unique_ptr<ScanEngine> engine_;
    std::uint64_t tickets_ = 0;
};

TEST_F(ScanOrdersTest, AnOkWriteSetsTheLineAndAnswersOk) {
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    const detail::Outcome outcome = one_outcome();
    EXPECT_EQ(outcome.ticket, lamp_on.ticket);
    EXPECT_EQ(outcome.status, SCADA_RESULT_OK);
    EXPECT_TRUE(outcome.sent);
    EXPECT_GT(outcome.sent_ns, 0);
    EXPECT_GE(outcome.last_sent_ns, outcome.sent_ns);
    EXPECT_TRUE(lines().lines[5].level);
    EXPECT_EQ(lines().lines[5].writes, 1U);
    EXPECT_EQ(engine().counts(0).orders_written, 1U);
    // A rw target too is written, not confirmed (8.10): no local output is
    // read back (the SCADA review of PR 332).
    EXPECT_EQ(tags().point(0, LAMP).writes, 1);
    EXPECT_EQ(tags().point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags().has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    // Each device of the open channel runs, with an epoch of its own.
    EXPECT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    EXPECT_GT(link().device(0).epoch(), 0U);
}

// 13.5: REFUSED, UNKNOWN and NOT_WRITTEN; all but NOT_WRITTEN use up the
// rate reservation (`sent`).
TEST_F(ScanOrdersTest, EachHalResultAnswersAsTheContractSays) {
    struct Case {
        void (*arrange)(TestLines&);
        std::uint8_t status;
        Reason reason;
        bool sent;
    };
    const std::array<Case, 3> cases{{
        {[](TestLines& set) { set.refusing_writes = 1; },
         SCADA_RESULT_DEVICE_ERROR, Reason::DEVICE_FAULT, true},
        {[](TestLines& set) { set.unknown_writes = 1; }, SCADA_RESULT_TIMEOUT,
         Reason::NO_RESPONSE, true},
        {[](TestLines& set) { set.unusable = true; }, SCADA_RESULT_REJECTED,
         Reason::COMM_FAIL, false},
    }};
    for (const Case& each : cases) {
        lines().unusable = false;
        each.arrange(lines());
        Order lamp_on = order(LAMP, OrderList::ON);
        admit(lamp_on);
        const detail::Outcome outcome = one_outcome();
        EXPECT_EQ(outcome.status, each.status);
        EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(each.reason));
        EXPECT_EQ(outcome.sent, each.sent);
        EXPECT_EQ(outcome.sent_ns > 0, each.sent);
    }
}

TEST_F(ScanOrdersTest, AFailedWriteOutputsAnswersEveryOrderNotWritten) {
    lines().failing_writes = 1;
    Order lamp = order(LAMP, OrderList::ON);
    Order valve = order(VALVE, OrderList::ON);
    admit(lamp);
    admit(valve);
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 2U);
    for (const detail::Outcome& outcome : taken) {
        expect_not_written(outcome);
    }
    EXPECT_EQ(lines().write_calls, 1U);
    EXPECT_EQ(engine().counts(0).write_failures, 1U);
    EXPECT_FALSE(lines().lines[5].level);
}

// A failed call whose lines have results of their own (D-411): the order
// that moved its line is answered OK and shown, the one whose line is not
// known NO_RESPONSE, never "nothing sent"; the device is DEMOTED all the
// same (D-344), with one error (11.1).
TEST_F(ScanOrdersTest, AFailedCallKeepsTheResultOfEachLine) {
    lines().failed_at_write = 1;
    Order lamp = order(LAMP, OrderList::ON);
    Order valve = order(VALVE, OrderList::ON);
    admit(lamp);
    admit(valve);
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 2U);
    EXPECT_EQ(taken.at(0).status, SCADA_RESULT_OK);
    EXPECT_EQ(taken.at(1).status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(taken.at(1).reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_TRUE(taken.at(0).sent && taken.at(1).sent);
    EXPECT_EQ(tags().point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    EXPECT_EQ(tags().point(0, VALVE).quality, tag::Quality::BAD);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_EQ(engine().counts(0).write_failures, 1U);
    const detail::LocalChannel* const local = engine().local(0);
    ASSERT_NE(local, nullptr);
    const DeviceCounts& counts = local->devices.at(0).counts;
    EXPECT_EQ(counts.errors, 1U);
    EXPECT_EQ(counts.last_status, static_cast<std::int64_t>(HalStatus::FAILED));
}

// REFUSED is an answer of the open only (13.5; #675): a write call that
// gives it is taken as FAILED, and its number is never published as
// last_status.
TEST_F(ScanOrdersTest, ARefusedWriteCallIsTakenAsFailed) {
    lines().refusing_cycle = true;
    lines().failing_writes = 1;
    Order lamp = order(LAMP, OrderList::ON);
    admit(lamp);
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_NE(taken.at(0).status, SCADA_RESULT_OK);
    EXPECT_EQ(engine().counts(0).write_failures, 1U);
    const detail::LocalChannel* const local = engine().local(0);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->devices.at(0).counts.last_status,
              static_cast<std::int64_t>(HalStatus::FAILED));
}

// 8.10: written, not confirmed.
TEST_F(ScanOrdersTest, AWriteOnlyTargetOnOkIsUncertainWithLocalTime) {
    Order valve_on = order(VALVE, OrderList::ON);
    admit(valve_on);
    ASSERT_EQ(one_outcome().status, SCADA_RESULT_OK);
    const RecordingTags::Written valve = tags().point(0, VALVE);
    EXPECT_EQ(valve.writes, 1);
    EXPECT_EQ(valve.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags().has_flag(0, VALVE, tag::QualityFlag::LOCAL_TIME));
    EXPECT_EQ(valve.value, 1);
}

// 13.2 (0.16): the level is not known; the tag keeps its last value.
TEST_F(ScanOrdersTest, AnUnknownWriteIsBadCommFailKeepingTheLastValue) {
    Order valve_on = order(VALVE, OrderList::ON);
    admit(valve_on);
    ASSERT_EQ(one_outcome().status, SCADA_RESULT_OK);
    lines().unknown_writes = 1;
    Order off = order(VALVE, OrderList::OFF);
    admit(off);
    const detail::Outcome outcome = one_outcome();
    EXPECT_EQ(outcome.status, SCADA_RESULT_TIMEOUT);
    const RecordingTags::Written valve = tags().point(0, VALVE);
    EXPECT_EQ(valve.quality, tag::Quality::BAD);
    EXPECT_TRUE(tags().has_flag(0, VALVE, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(valve.value, 1);  // the last value, not the order's
}

// 13.2 (0.16): the later write that settles an UNKNOWN is an OK, after
// which the target is written, not confirmed, again (8.10).
TEST_F(ScanOrdersTest, AnOkAfterAnUnknownSettlesTheTarget) {
    lines().unknown_writes = 1;
    Order unknown = order(LAMP, OrderList::ON);
    admit(unknown);
    ASSERT_EQ(one_outcome().status, SCADA_RESULT_TIMEOUT);
    ASSERT_EQ(tags().point(0, LAMP).quality, tag::Quality::BAD);
    Order settled = order(LAMP, OrderList::ON);
    admit(settled);
    ASSERT_EQ(one_outcome().status, SCADA_RESULT_OK);
    const RecordingTags::Written lamp = tags().point(0, LAMP);
    EXPECT_EQ(lamp.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags().has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    EXPECT_FALSE(tags().has_flag(0, LAMP, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(lamp.value, 1);
}

TEST_F(ScanOrdersTest, AChannelNotOpenRefusesWithoutAHalCall) {
    build(nullptr);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::CONNECTING);
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    const detail::Outcome outcome = one_outcome();
    EXPECT_EQ(outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(outcome.sent);
    EXPECT_EQ(lines().write_calls, 0U);
    EXPECT_EQ(engine().counts(0).reads, 0U);
}

// 8.2 check 8: the command thread refuses a request to a disabled device
// CONFIG_MISMATCH by the state its channel publishes, so the scan publishes
// DISABLED, as a protocol channel's worker does.
TEST_F(ScanOrdersTest, ADisabledDeviceOfAnOpenChannelIsPublishedDisabled) {
    channel().devices.at(1).enabled = false;
    build(state());
    EXPECT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    EXPECT_EQ(link().device(1).state(), DeviceStatus::DISABLED);
    engine().scan();
    EXPECT_EQ(link().device(1).state(), DeviceStatus::DISABLED);
}

// 11.3, "channel not run": the compile makes a channel its backend cannot
// run a disabled one, and commands to it are refused as for one. An order
// that came before the state was published is refused the same way.
TEST_F(ScanOrdersTest, ADisabledDevicesPointsAreNeverWritten) {
    channel().devices.at(1).enabled = false;
    // A sample all the same, as a backend that ignored `enabled` would give
    // (the test HAL leaves the device out): d2's sensor, point 3.
    lines().extra_samples = {3};
    build(state());
    engine().scan();
    engine().scan();
    EXPECT_GT(tags().point(0, 0).writes, 0);  // d1's button, scanned
    EXPECT_EQ(tags().point(1, 0).writes, 0);
    EXPECT_EQ(engine().counts(0).missing_samples, 0U);
    EXPECT_EQ(engine().counts(0).stray_samples, 2U);
}

// Neither at a channel not open, whose other points turn BAD COMM_FAIL.
TEST_F(ScanOrdersTest, ADisabledDeviceOfAChannelNotOpenIsNotWrittenCommFail) {
    channel().devices.at(1).enabled = false;
    build(nullptr);
    engine().scan();
    EXPECT_TRUE(tags().has_flag(0, 0, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(tags().point(1, 0).writes, 0);
}

// Neither for a channel disabled as a whole: its points keep 9.1's
// NOT_INIT, without COMM_FAIL (3.5).
TEST_F(ScanOrdersTest, ADisabledChannelsPointsAreNeverWritten) {
    channel().enabled = false;
    build(nullptr);
    engine().scan();
    EXPECT_EQ(tags().point(0, 0).writes, 0);
    EXPECT_EQ(tags().point(0, LAMP).writes, 0);
    EXPECT_EQ(tags().point(1, 0).writes, 0);
    EXPECT_EQ(engine().counts(0).reads, 0U);
}

TEST_F(ScanOrdersTest, ADisabledChannelIsPublishedDisabledAndRefusesItsOrders) {
    channel().enabled = false;
    build(nullptr);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DISABLED);
    EXPECT_EQ(link().device(1).state(), DeviceStatus::DISABLED);
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    const detail::Outcome outcome = one_outcome();
    EXPECT_EQ(outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(outcome.reason,
              static_cast<std::uint16_t>(Reason::CONFIG_MISMATCH));
    EXPECT_FALSE(outcome.sent);
    EXPECT_EQ(lines().write_calls, 0U);
}

// Check 11 and the execution checks: nothing is written, nothing sent.
TEST_F(ScanOrdersTest, TheChecksBeforeTheWriteRefuseWithNothingSent) {
    Order expired = order(LAMP, OrderList::ON);
    expired.request.expiry_mono_ns = 1;
    admit(expired);
    const detail::Outcome late = one_outcome();
    EXPECT_NE(late.status, SCADA_RESULT_OK);
    EXPECT_FALSE(late.sent);

    Order moved = order(LAMP, OrderList::ON);
    moved.epoch = link().device(0).epoch() + 1;
    admit(moved);
    const detail::Outcome restarted = one_outcome();
    EXPECT_EQ(restarted.reason,
              static_cast<std::uint16_t>(Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(restarted.sent);

    Order old = order(LAMP, OrderList::ON);
    old.generation = 1;
    admit(old);
    const detail::Outcome other = one_outcome();
    EXPECT_EQ(other.status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(other.reason, static_cast<std::uint16_t>(Reason::NOT_STARTED));

    Order reloaded = order(LAMP, OrderList::ON);
    reloaded.config_epoch = 7;
    admit(reloaded);
    EXPECT_EQ(one_outcome().status, SCADA_RESULT_ABORTED);

    EXPECT_EQ(lines().write_calls, 0U);
}

// DI 3.5's local row (0.36; D-344): a failed read_inputs makes the devices
// DEMOTED; an order checked under that state is refused DEVICE_UNAVAILABLE
// with nothing sent, as check 8 refuses it.
TEST_F(ScanOrdersTest, AnOrderToADemotedDeviceIsRefusedWithNothingSent) {
    lines().failing_reads = 1;
    engine().scan();
    ASSERT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    const detail::Outcome refused = one_outcome();
    EXPECT_EQ(refused.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(refused.reason,
              static_cast<std::uint16_t>(Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(refused.sent);
    EXPECT_EQ(lines().write_calls, 0U);
}

// One failed read, then the OK reads that make the device RUNNING again
// (D-344).
void demote_and_return(ScanEngine& engine, TestLines& lines) {
    lines.failing_reads = 1;
    engine.scan();
    for (std::uint32_t cycle = 0; cycle < detail::RECOVERY_CYCLES; ++cycle) {
        engine.scan();
    }
}

// The epoch moves at every change (D-344): an order checked while the
// device ran is refused after a DEMOTED → RUNNING cycle, though the device
// runs again.
TEST_F(ScanOrdersTest, AnOrderCheckedBeforeADemotionIsRefusedAfterTheReturn) {
    Order before = order(LAMP, OrderList::ON);
    demote_and_return(engine(), lines());
    ASSERT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    ASSERT_NE(link().device(0).epoch(), before.epoch);
    admit(before);
    const detail::Outcome stale = one_outcome();
    EXPECT_EQ(stale.reason,
              static_cast<std::uint16_t>(Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(stale.sent);
    EXPECT_EQ(lines().write_calls, 0U);
}

// An order checked after the return carries the new epoch and is written.
TEST_F(ScanOrdersTest, AnOrderCheckedAfterTheReturnIsWritten) {
    demote_and_return(engine(), lines());
    Order after = order(LAMP, OrderList::ON);
    admit(after);
    EXPECT_EQ(one_outcome().status, SCADA_RESULT_OK);
    EXPECT_EQ(lines().write_calls, 1U);
}

// An order written in the cycle whose read then fails keeps its own write
// result (13.5; D-344): write_outputs comes before read_inputs.
TEST_F(ScanOrdersTest, AnOrderWrittenBeforeAFailedReadKeepsItsResult) {
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    lines().failing_reads = 1;
    const detail::Outcome written = one_outcome();
    EXPECT_EQ(written.status, SCADA_RESULT_OK);
    EXPECT_TRUE(written.sent);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
}

// A failed write_outputs demotes the device as a failed read does (3.5,
// 13.5; D-344, D-353): before its order is answered, with a later order
// refused DEVICE_UNAVAILABLE, until ten OK reads in a row, the read of the
// same cycle the first of them.
TEST_F(ScanOrdersTest, AFailedWriteDemotesTheDeviceUntilTenOkReads) {
    lines().failing_writes = 1;
    expect_not_written(outcome_of_one(order(LAMP, OrderList::ON)));
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_EQ(link().device(1).state(), DeviceStatus::DEMOTED);
    const std::uint32_t calls = lines().write_calls;
    expect_answer(outcome_of_one(order(LAMP, OrderList::ON)),
                  SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE);
    EXPECT_EQ(lines().write_calls, calls);
    for (std::uint32_t read = 2; read < detail::RECOVERY_CYCLES - 1; ++read) {
        engine().scan();
    }
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);  // nine reads
    engine().scan();
    EXPECT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    EXPECT_EQ(outcome_of_one(order(LAMP, OrderList::ON)).status,
              SCADA_RESULT_OK);
}

// One line whose level is not known makes the call FAILED, and a FAILED call
// demotes every device of the channel (D-344): the other device's orders are
// refused too, until ten OK reads (D-411, the SCADA review of PR 662).
TEST_F(ScanOrdersTest, OneUnknownLineRefusesTheOrdersOfTheOtherDevice) {
    const auto fan_on = [this] {
        Order made = order(LAMP, OrderList::ON);
        made.device = 1;
        made.point = FAN;
        made.output = 0;  // d2's only output
        made.epoch = link().device(1).epoch();
        return made;
    };
    lines().failed_at_write = 0;
    EXPECT_EQ(outcome_of_one(order(LAMP, OrderList::ON)).status,
              SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(link().device(1).state(), DeviceStatus::DEMOTED);
    expect_answer(outcome_of_one(fan_on()), SCADA_RESULT_REJECTED,
                  Reason::DEVICE_UNAVAILABLE);
    EXPECT_FALSE(lines().lines[8].level);
    for (std::uint32_t read = 2; read < detail::RECOVERY_CYCLES; ++read) {
        engine().scan();
    }
    EXPECT_EQ(outcome_of_one(fan_on()).status, SCADA_RESULT_OK);
    EXPECT_TRUE(lines().lines[8].level);
}

// The refusal is posted after the device's state: whoever sees the answer
// reads DEMOTED with it (3.5; D-344).
TEST_F(ScanOrdersTest, TheAnswerOfAFailedWriteFindsTheDeviceDemoted) {
    AnswerWatch watch(link());
    build(state(), watch);
    engine().scan();
    ASSERT_EQ(link().device(0).state(), DeviceStatus::RUNNING);
    lines().failing_writes = 1;
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    engine().scan();
    EXPECT_EQ(watch.answers(), 1);
    EXPECT_EQ(watch.state(), DeviceStatus::DEMOTED);
}

// A write call is one request of each device with a line in it, and one
// error when a line of the device was not written OK (11.1; D-355).
TEST_F(ScanOrdersTest, AWriteCallCountsOncePerDeviceAndAnErrorOncePerCall) {
    const detail::LocalChannel* const local = engine().local(0);
    ASSERT_NE(local, nullptr);
    const DeviceCounts& written = local->devices.at(0).counts;
    const DeviceCounts& other = local->devices.at(1).counts;
    Order lamp = order(LAMP, OrderList::ON);
    Order valve = order(VALVE, OrderList::ON);
    admit(lamp);
    admit(valve);
    engine().scan();  // one write call with both lines, and one read
    ASSERT_EQ(outcomes().size(), 2U);
    EXPECT_EQ(written.requests, 2U);
    EXPECT_EQ(written.errors, 0U);
    EXPECT_EQ(other.requests, 1U);  // its read alone
    lines().failing_writes = 1;
    Order lamp_again = order(LAMP, OrderList::OFF);
    Order valve_again = order(VALVE, OrderList::OFF);
    admit(lamp_again);
    admit(valve_again);
    engine().scan();
    ASSERT_EQ(outcomes().size(), 2U);
    EXPECT_EQ(written.requests, 4U);
    EXPECT_EQ(written.errors, 1U);  // two lines not written, one call
    EXPECT_EQ(written.last_status,
              static_cast<std::int64_t>(HalStatus::FAILED));
    EXPECT_EQ(other.errors, 0U);
}

// R-21: check 6 again right before the write.
TEST_F(ScanOrdersTest, AnAutoOrderUnderLocalControlIsNotAuthorised) {
    host().allow(false);
    Order automatic = order(LAMP, OrderList::ON);
    automatic.request.source = SCADA_SOURCE_AUTO;
    admit(automatic);
    const detail::Outcome refused = one_outcome();
    EXPECT_EQ(refused.status, SCADA_RESULT_NOT_AUTHORISED);
    EXPECT_EQ(refused.reason,
              static_cast<std::uint16_t>(Reason::LOCAL_AUTHORITY));
    EXPECT_EQ(lines().write_calls, 0U);
    host().allow(true);
    Order allowed = order(LAMP, OrderList::ON);
    allowed.request.source = SCADA_SOURCE_AUTO;
    admit(allowed);
    EXPECT_EQ(one_outcome().status, SCADA_RESULT_OK);
    EXPECT_EQ(host().asked(), 2);
}

// 8.14: OK once the scan's next read delivered the point, and the tag holds
// that read's value when the outcome is posted; one wake (13.3).
TEST_F(ScanOrdersTest, AReadNowOfAnInputIsOkAfterTheNextRead) {
    engine().scan();
    const std::uint64_t reads = engine().counts(0).reads;
    const int writes = tags().point(0, 0).writes;
    lines().lines[3].level = true;
    Order read = read_now(0, 0);
    admit(read);
    EXPECT_EQ(wakes(), 0U);
    const detail::Outcome outcome = one_outcome();
    EXPECT_EQ(outcome.ticket, read.ticket);
    expect_answer(outcome, SCADA_RESULT_OK, Reason::NONE);
    EXPECT_EQ(engine().counts(0).reads, reads + 1);
    EXPECT_GT(tags().point(0, 0).writes, writes);
    EXPECT_EQ(wakes(), 1U);
    // Answered once: the next cycles post nothing.
    engine().scan();
    EXPECT_TRUE(outcomes().empty());
    EXPECT_EQ(wakes(), 0U);
}

// The point is the channel's, not the first device's: d2's sensor.
TEST_F(ScanOrdersTest, AReadNowNamesItsDevicesPoint) {
    lines().omitted_point = 0;  // d1's button is not read
    expect_answer(outcome_of_one(read_now(1, 0)), SCADA_RESULT_OK,
                  Reason::NONE);
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_TIMEOUT,
                  Reason::NO_RESPONSE);
}

// COMM_FAIL is a time-out (8.14): the whole read failed, the read left the
// point out, or its sample says so.
TEST_F(ScanOrdersTest, AReadNowWhoseReadFailedTimesOut) {
    lines().failing_reads = 1;
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_TIMEOUT,
                  Reason::NO_RESPONSE);
    lines().failing_point = 0;
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_TIMEOUT,
                  Reason::NO_RESPONSE);
    lines().failing_point.reset();
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_OK,
                  Reason::NONE);
}

// 13.2 (0.36; D-344): a READ_NOW to a DEMOTED device is answered by the
// scan's next read, TIMEOUT or OK, whatever state and epoch check 8 read.
// It sends nothing of its own, so 8.14's one probe in 10 s does not apply:
// two in a row are both answered so.
TEST_F(ScanOrdersTest, AReadNowOfADemotedDeviceIsAnsweredByTheNextRead) {
    const Order before = read_now(0, 0);  // checked while the device ran
    lines().failing_reads = 3;
    engine().scan();
    ASSERT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    const std::uint64_t reads = engine().counts(0).reads;
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_TIMEOUT,
                  Reason::NO_RESPONSE);
    expect_answer(outcome_of_one(before), SCADA_RESULT_TIMEOUT,
                  Reason::NO_RESPONSE);
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_OK,
                  Reason::NONE);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_OK,
                  Reason::NONE);
    EXPECT_EQ(link().device(0).state(), DeviceStatus::DEMOTED);
    EXPECT_EQ(engine().counts(0).reads, reads + 4);  // the scans' own
}

// Refused before the read: an output's line is never read back (13.2), an
// index the channel does not have, an expiry passed, and an order of
// another generation or configuration.
TEST_F(ScanOrdersTest, AReadNowThatCannotBeReadIsRefused) {
    expect_answer(outcome_of_one(read_now(0, LAMP)), SCADA_RESULT_REJECTED,
                  Reason::NOT_SUPPORTED);
    expect_answer(outcome_of_one(read_now(0, 9)), SCADA_RESULT_REJECTED,
                  Reason::NOT_SUPPORTED);
    expect_answer(outcome_of_one(read_now(9, 0)), SCADA_RESULT_REJECTED,
                  Reason::NOT_SUPPORTED);
    Order expired = read_now(0, 0);
    expired.request.expiry_mono_ns = 1;
    EXPECT_NE(outcome_of_one(expired).status, SCADA_RESULT_OK);
    Order old = read_now(0, 0);
    old.generation = 1;
    expect_answer(outcome_of_one(old), SCADA_RESULT_ABORTED,
                  Reason::NOT_STARTED);
    Order reloaded = read_now(0, 0);
    reloaded.config_epoch = 7;
    expect_answer(outcome_of_one(reloaded), SCADA_RESULT_ABORTED,
                  Reason::NOT_STARTED);
}

TEST_F(ScanOrdersTest, AReadNowOfAChannelNotOpenIsRefusedWithoutAHalCall) {
    build(nullptr);
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_REJECTED,
                  Reason::COMM_FAIL);
    EXPECT_EQ(engine().counts(0).reads, 0U);
}

TEST_F(ScanOrdersTest, AReadNowOfADisabledDeviceOrChannelIsAMismatch) {
    channel().devices.at(1).enabled = false;
    build(state());
    expect_answer(outcome_of_one(read_now(1, 0)), SCADA_RESULT_REJECTED,
                  Reason::CONFIG_MISMATCH);
    channel().enabled = false;
    build(nullptr);
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_REJECTED,
                  Reason::CONFIG_MISMATCH);
}

// D-254: from the cycle that takes the stop on, nothing is started.
TEST_F(ScanOrdersTest, AReadNowAfterTheStopRequestIsAborted) {
    engine().request_fail_safe_shutdown();
    expect_answer(outcome_of_one(read_now(0, 0)), SCADA_RESULT_ABORTED,
                  Reason::NOT_STARTED);
}

// As many as the link holds are answered by one read, with one wake.
TEST_F(ScanOrdersTest, AFullLinkOfReadNowsIsAnsweredInOneCycle) {
    for (std::size_t each = 0; each < CAPACITY; ++each) {
        Order read = read_now(0, 0);
        admit(read);
    }
    engine().scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), CAPACITY);
    for (const detail::Outcome& outcome : taken) {
        expect_answer(outcome, SCADA_RESULT_OK, Reason::NONE);
    }
    EXPECT_EQ(wakes(), 1U);
    EXPECT_EQ(link().in_flight(), 0U);
}

TEST_F(ScanOrdersTest, AReadNowTheStopClaimedFirstIsNotAnswered) {
    Order read = read_now(0, 0);
    admit(read);
    ASSERT_TRUE(link().stop_claim(read.cell, read.sequence));
    engine().scan();
    EXPECT_TRUE(outcomes().empty());
    EXPECT_EQ(wakes(), 0U);
}

// The stop's claim wins: nothing written, nothing posted by the scan.
TEST_F(ScanOrdersTest, AnOrderTheStopClaimedFirstIsNeitherWrittenNorAnswered) {
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    ASSERT_TRUE(link().stop_claim(lamp_on.cell, lamp_on.sequence));
    engine().scan();
    EXPECT_TRUE(outcomes().empty());
    EXPECT_EQ(lines().write_calls, 0U);
    EXPECT_EQ(wakes(), 0U);
}

// At most one write per line in a call: the later order is written the
// next cycle, in the order taken.
TEST_F(ScanOrdersTest, TwoOrdersOfOneLineAreWrittenInTwoCyclesInOrder) {
    Order lamp_on = order(LAMP, OrderList::ON);
    Order off = order(LAMP, OrderList::OFF);
    admit(lamp_on);
    admit(off);
    const detail::Outcome first = one_outcome();
    EXPECT_EQ(first.ticket, lamp_on.ticket);
    EXPECT_TRUE(lines().lines[5].level);
    const detail::Outcome second = one_outcome();
    EXPECT_EQ(second.ticket, off.ticket);
    EXPECT_FALSE(lines().lines[5].level);
    EXPECT_EQ(lines().lines[5].writes, 2U);
}

// 13.3 (0.16): one write of the eventfd per cycle that posted, after the
// last outcome; none in a cycle that posted nothing.
TEST_F(ScanOrdersTest, OneWakePerCycleThatPostedAndNoneOtherwise) {
    // The expired order first: refused before the lamp's write takes its
    // line, so all three end in one cycle.
    Order expired = order(LAMP, OrderList::OFF);
    expired.request.expiry_mono_ns = 1;
    Order lamp = order(LAMP, OrderList::ON);
    Order valve = order(VALVE, OrderList::ON);
    admit(expired);
    admit(lamp);
    admit(valve);
    EXPECT_EQ(wakes(), 0U);  // an admit raises nothing
    engine().scan();
    EXPECT_EQ(outcomes().size(), 3U);
    EXPECT_EQ(wakes(), 1U);
    engine().scan();
    EXPECT_EQ(wakes(), 0U);
}

// Two links that both posted in a cycle: still one wake of the command
// thread, after the last channel (13.3, 0.16): the bound holds across
// links, each a copy of the one eventfd.
TEST_F(ScanOrdersTest, TwoLinksThatPostedMakeOneWake) {
    OrderLink second{CAPACITY, 2};
    build_two(second);
    Order lamp_on = order(LAMP, OrderList::ON);
    Order valve_on = order(VALVE, OrderList::ON);
    admit(lamp_on);
    ASSERT_TRUE(second.admit(valve_on));
    (void)wakes();
    engine().scan();
    EXPECT_EQ(outcomes().size(), 1U);
    detail::Outcome outcome{};
    EXPECT_TRUE(second.take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, valve_on.ticket);
    EXPECT_EQ(wakes(), 1U);
}

// EAGAIN: the counter is full, so the eventfd is readable already; the
// command thread still finds the outcome, and nothing is counted.
TEST_F(ScanOrdersTest, AFullWakeCounterIsAWakeAndTheOutcomeIsSeen) {
    const std::uint64_t nearly_full = 0xFFFF'FFFF'FFFF'FFFEU;
    ASSERT_EQ(::write(wake_fd(), &nearly_full, sizeof(nearly_full)),
              static_cast<ssize_t>(sizeof(nearly_full)));
    Order lamp_on = order(LAMP, OrderList::ON);
    admit(lamp_on);
    engine().scan();
    EXPECT_EQ(engine().wake_errors(), 0U);
    EXPECT_EQ(wakes(), nearly_full);  // readable, and the write was refused
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_EQ(taken.front().status, SCADA_RESULT_OK);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
