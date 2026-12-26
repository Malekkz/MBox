// READ_NOW in the engine (driver interface contract 8.14; decision D-183;
// the committee's rulings on 6b-3): the request it sends, its result, the
// probe of a demoted device and its spacing per unit, and what it leaves
// alone. Review by a person: command handling.

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint32_t NORMAL_GROUP = 1;  // 1 s

// NOLINTBEGIN(misc-non-private-member-variables-in-classes): test rigs whose parts are their interface
// The worker's side: the epochs it gives and every end it gets.
struct Host final : OrderHost {
    std::map<std::uint32_t, std::uint64_t> epochs;
    std::vector<OrderEnd> ends;
    std::vector<std::uint64_t> claims;
    std::vector<std::int64_t> ended_at;  // the clock at each end
    const SimClock* clock = nullptr;
    bool grant = true;

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override {
        const auto found = epochs.find(device);
        return found == epochs.end() ? 0 : found->second;
    }
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT bool claim(std::uint64_t ticket) noexcept override {
        claims.push_back(ticket);
        return grant;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        ends.push_back(end);
        ended_at.push_back(clock == nullptr ? 0 : clock->monotonic_ns());
    }
};

// `units` devices on TCP (unit ids 1 to `units`), each with one point at
// register 0 in the normal group (1 s). Demotion after 3 failures, and a
// back-off of 30 s, so that only a READ_NOW probes within a test.
CompiledChannel channel_of(std::uint8_t units,
                           std::uint32_t group = NORMAL_GROUP) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, group)});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 64});
    for (CompiledDevice& device : channel.devices) {
        device.failure = FailureRules{.timeout_ns = 100 * MILLISECOND,
                                      .retries = 2,
                                      .demote_after = 3,
                                      .backoff_ns = 30 * SECOND,
                                      .backoff_max_ns = 30 * SECOND};
    }
    return channel;
}

struct Rig {
    explicit Rig(CompiledChannel made, bool map_all = true)
        : channel(std::move(made)) {
        for (std::uint8_t unit = 1; map_all && unit <= channel.devices.size();
             ++unit) {
            bus.map(unit, 0, 0, 199);
        }
        host.clock = &clock;
        engine.set_order_host(host);
    }
    // Runs until `end_ns` (monotonic).
    void run_until(std::int64_t end_ns) {
        (void)run_engine(engine, clock, end_ns);
    }
    void run_for(std::int64_t duration_ns) {
        run_until(clock.monotonic_ns() + duration_ns);
    }
    // Every device RUNNING, its first poll answered.
    void start() {
        run_until(SECOND / 2);
        for (std::uint32_t device = 0; device < channel.devices.size();
             ++device) {
            ASSERT_EQ(engine.failures().state(device), DeviceStatus::RUNNING);
            host.epochs[device] = engine.failures().epoch(device);
        }
    }
    [[nodiscard]] EngineOrder read_now(std::uint64_t ticket,
                                       std::uint32_t device = 0,
                                       std::uint32_t point = 0) const {
        return EngineOrder{.ticket = ticket,
                           .expiry_ns = clock.monotonic_ns() + 10 * SECOND,
                           .epoch = host.epoch(device),
                           .device = device,
                           .point = point,
                           .read_now = true};
    }
    // Requests to unit `unit` in the bus's log from position `from`.
    [[nodiscard]] std::size_t requests_to(std::uint8_t unit,
                                          std::size_t from = 0) const {
        const auto log = std::span(bus.log()).subspan(from);
        return static_cast<std::size_t>(std::count_if(
            log.begin(), log.end(), [unit](const LoggedRequest& request) {
                return request.unit_id == unit;
            }));
    }
    [[nodiscard]] const OrderEnd& end() const { return host.ends.back(); }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport{bus, clock, LATENCY};
    RecordingTags tags;
    TestProtocol protocol;
    Host host;
    ChannelEngine engine{channel, protocol, transport, clock, tags};
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

Answer of(std::uint8_t status, Reason reason, std::uint32_t raw = 0) {
    return Answer{.status = status, .reason = reason, .raw = raw};
}

// Demotes device 0: unit 1 silent until three polls (with their retries)
// failed. It stays silent.
void demote(Rig& rig) {
    rig.bus.fault(1, SimBus::Fault::SILENT);
    for (int second = 0;
         second < 10 && rig.engine.failures().state(0) != DeviceStatus::DEMOTED;
         ++second) {
        rig.run_for(SECOND);
    }
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
    rig.host.epochs[0] = rig.engine.failures().epoch(0);
}

// Makes device 0 REFUSING: unit 1 refuses service for a full period of
// the slow group (10 s).
void refuse(Rig& rig) {
    rig.bus.fault(1, SimBus::Fault::REFUSES_SERVICE);
    rig.run_for(11 * SECOND);
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::REFUSING);
    rig.host.epochs[0] = rig.engine.failures().epoch(0);
}

TEST(EngineReadNow, AReadNowOfARefusingDeviceIsAProbeAtOnce) {
    // The owner's ruling on #364 (DI 0.19, D-278): a READ_NOW may probe a
    // refusing device at once, as a demoted one; an answer with values
    // recovers it to INITIALISING.
    Rig rig(channel_of(1));
    rig.start();
    refuse(rig);
    rig.bus.fault(1, SimBus::Fault::NONE);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_NE(rig.engine.failures().state(0), DeviceStatus::REFUSING);
}

TEST(EngineReadNow, AReadNowReadsItsPointOnceAndIsAnsweredOk) {
    Rig rig(channel_of(1));
    rig.start();
    rig.bus.set(1, 0, 0, 77);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);  // before the next poll
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 77);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(EngineReadNow, AReadNotAnsweredIsATimeOutAndIsNotRetried) {
    // Q2: one attempt; it counts toward demotion.
    Rig rig(channel_of(1));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::SILENT);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(300 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.engine.failures().failures(0), 1U);
}

TEST(EngineReadNow, AGatewaysNoPathIsATimeOutWithItsCode) {
    // 8.14 and annex A: a gateway's "no path" (0A) to a read is COMM_FAIL
    // for that unit, so the READ_NOW is TIMEOUT NO_RESPONSE, sent once and
    // counted toward demotion, with the gateway's code (DI 8.8, R-4; #406).
    Rig rig(channel_of(1));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::UNREACHABLE);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE, UNREACHABLE_CODE));
    EXPECT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.engine.failures().failures(0), 1U);
}

TEST(EngineReadNow, AGatewaysTargetSilentIsATimeOutWithItsCode) {
    // As 0A: "target silent" (0B) to a read is COMM_FAIL for that unit,
    // TIMEOUT NO_RESPONSE with the gateway's code (R-19 changes writes
    // only).
    Rig rig(channel_of(1));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::TARGET_SILENT);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE,
                                   TARGET_SILENT_CODE));
    EXPECT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.engine.failures().failures(0), 1U);
}

TEST(EngineReadNow, AReadNowTimeOutIsNotInTheRunOfTimeOuts) {
    // The committee on 6b-3: never the run of consecutive time-outs (7.3).
    // A run of 2 closes the connection; with no retries, a READ_NOW's
    // time-out and then a poll's are a run of one, and it stays open.
    CompiledChannel channel = channel_of(1, 2);  // slow group: 10 s
    channel.connection.lost_after_timeouts = 2;
    channel.devices[0].failure.retries = 0;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::SILENT);
    const int connects = rig.transport.connects();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    const std::size_t from = rig.bus.log().size();
    rig.run_for(10 * SECOND);  // the next poll, which times out
    ASSERT_GE(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.transport.connects(), connects);
}

TEST(EngineReadNow, ABusyDeviceIsRejectedBusy) {
    Rig rig(channel_of(1));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::BUSY);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    // With the device's code (DI 8.8; #406).
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::BUSY, BUSY_CODE));
    // Busy is no failure (7.4): nothing toward demotion.
    EXPECT_EQ(rig.engine.failures().failures(0), 0U);
}

TEST(EngineReadNow, ARequestWithASideEffectIsNeverSent) {
    // B1: the planner may put a normal point into a request that reads a
    // side-effect range (6.6). NOT_SUPPORTED, nothing sent.
    CompiledChannel channel = channel_of(1);
    for (Request& request : channel.devices[0].plan.requests) {
        request.side_effect = true;
    }
    Rig rig(std::move(channel));
    rig.run_until(SECOND / 2);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    ASSERT_EQ(rig.host.ends.size(), 1U);  // at once
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    EXPECT_FALSE(rig.end().sent);
    rig.run_for(50 * MILLISECOND);
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, AnExclusiveOrChainedRequestIsNeverSent) {
    // B1 and B2: never half a chain, never an exclusive range.
    for (const bool chained : {true, false}) {
        CompiledChannel channel = channel_of(1);
        for (Request& request : channel.devices[0].plan.requests) {
            (chained ? request.chain_member : request.exclusive) = true;
        }
        Rig rig(std::move(channel));
        rig.engine.add_order(rig.read_now(1));
        ASSERT_EQ(rig.host.ends.size(), 1U);
        EXPECT_EQ(rig.end().answer,
                  of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED))
            << chained;
    }
}

TEST(EngineReadNow, AWriteOnlyPointIsNotRead) {
    CompiledChannel channel = channel_of(1);
    channel.devices[0].points[0].access = Access::WO;
    Rig rig(std::move(channel));
    rig.engine.add_order(rig.read_now(1));
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
}

TEST(EngineReadNow, OneReadNowOfAPointAtATime) {
    // The committee on 6b-3 (starvation): a further one is BUSY.
    Rig rig(channel_of(1));
    rig.start();
    rig.engine.add_order(rig.read_now(1));
    rig.engine.add_order(rig.read_now(2));
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().ticket, 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::BUSY));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().ticket, 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
}

TEST(EngineReadNow, ADeviceWhoseEpochMovedIsNotRead) {
    // The gate: RUNNING with the epoch check 8 read, or refused.
    Rig rig(channel_of(1));
    rig.start();
    EngineOrder order = rig.read_now(1);
    order.epoch += 1;
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(order);
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, AReadNowProbesADemotedDeviceAndRecoversIt) {
    // 8.14: sent at once with the probe's time-out; a valid answer
    // recovers the device, long before its 30 s back-off.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    rig.bus.fault(1, SimBus::Fault::NONE);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_NE(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
}

TEST(EngineReadNow, AReadNowProbesAnswerLeavesTheRunWithNoUnitEligible) {
    // 7.3, D-375: an operator's READ_NOW as a probe never adds to the run,
    // so its answer never empties it either, even while no unit is
    // eligible (only the scheduled probes count then).
    CompiledChannel channel = channel_of(1);
    channel.connection.lost_after_timeouts = 10;  // the demotion loses nothing
    Rig rig(std::move(channel));
    rig.start();
    demote(rig);
    const std::uint32_t run = rig.engine.failures().timeout_run();
    ASSERT_GE(run, 1U);
    rig.bus.fault(1, SimBus::Fault::NONE);
    rig.engine.add_order(rig.read_now(1));
    // One exchange at a time, until the READ_NOW has ended: the recovered
    // device's own poll, which would empty the run, comes after.
    for (int index = 0; index < 10'000 && rig.host.ends.empty(); ++index) {
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.engine.step()));
    }
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.engine.failures().timeout_run(), run);
}

TEST(EngineReadNow, OneProbeOfAUnitIn10Seconds) {
    // 8.14, per physical unit, from the send: a further one is BUSY with
    // nothing sent; after 10 s one is sent again.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(2));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::BUSY));
    EXPECT_EQ(rig.requests_to(1, from), 0U);
    rig.run_for(9 * SECOND);
    rig.engine.add_order(rig.read_now(3));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
}

TEST(EngineReadNow, TheProbeSpacingIsPerUnit) {
    // Two devices of one unit (3.4): a probe of one holds the other.
    CompiledChannel channel = channel_of(1);
    CompiledChannel twins = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, NORMAL_GROUP)},
         {.name = "d2", .unit_id = 1, .points = adjacent(1, 1, NORMAL_GROUP)}},
        ReadRules{.max_units = 64});
    for (CompiledDevice& device : twins.devices) {
        device.failure = channel.devices[0].failure;
    }
    channel = std::move(twins);
    channel.devices[0].unit = 7;
    channel.devices[1].unit = 7;
    Rig rig(std::move(channel));
    rig.start();
    demote(rig);
    ASSERT_EQ(rig.engine.failures().state(1), DeviceStatus::DEMOTED);
    rig.host.epochs[1] = rig.engine.failures().epoch(1);
    rig.engine.add_order(rig.read_now(1, 0));
    rig.run_for(SECOND);
    rig.engine.add_order(rig.read_now(2, 1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::BUSY));
}

TEST(EngineReadNow, ASplitRequestIsReadByTheSplitFormOfThePoint) {
    // 6.3: points 0 and 1 in one request, register 1 not on the device.
    // The polls split it; a READ_NOW of point 0 then sends its split form
    // alone, and one of point 1 finds it ABSENT and answers OK with
    // nothing sent (the tag says which).
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, NORMAL_GROUP)}},
        ReadRules{.max_units = 64});
    channel.devices[0].failure = channel_of(1).devices[0].failure;
    Rig rig(std::move(channel), false);
    rig.bus.map(1, 0, 0, 0);
    rig.start();
    ASSERT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);  // ABSENT
    rig.bus.set(1, 0, 0, 33);
    std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1, 0, 0));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    ASSERT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.bus.log().back().count, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 33);
    from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(2, 0, 1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, AReadNowWithNoConnectionIsCommFailAtItsExpiry) {
    // The committee on 6b-3: not connected is REJECTED COMM_FAIL, not
    // TIMEOUT, and nothing is sent.
    Rig rig(channel_of(1));
    rig.start();
    rig.transport.refuse_connects(1000, MILLISECOND);
    rig.transport.close_by_peer();
    rig.run_for(10 * MILLISECOND);
    ASSERT_FALSE(rig.engine.connected());
    EngineOrder order = rig.read_now(1);
    order.expiry_ns = rig.clock.monotonic_ns() + SECOND;
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(order);
    rig.run_for(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, AnOrderTheStopTookIsNeverSent) {
    Rig rig(channel_of(1));
    rig.start();
    rig.host.grant = false;  // the stop claimed it first
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    EXPECT_TRUE(rig.host.ends.empty());
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, PollsKeepTheirPeriodUnderSteadyReadNows) {
    // The committee on 6b-3 (starvation): unit 2's point polled every
    // 200 ms while unit 1's point is read now every 20 ms for 4 s.
    Rig rig(make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, NORMAL_GROUP)},
         {.name = "d2", .unit_id = 2, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 64}));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    for (std::uint64_t ticket = 1; ticket <= 200; ++ticket) {
        rig.engine.add_order(rig.read_now(ticket));
        rig.run_for(20 * MILLISECOND);
    }
    EXPECT_GE(rig.requests_to(2, from), 19U);
    EXPECT_GE(rig.requests_to(1, from), 150U);
}

// Demotes device 0 of `rig` whatever its time-out: unit 1 silent until
// DEMOTED, up to `limit_ns`.
void demote_within(Rig& rig, std::int64_t limit_ns) {
    rig.bus.fault(1, SimBus::Fault::SILENT);
    const std::int64_t end = rig.clock.monotonic_ns() + limit_ns;
    while (rig.clock.monotonic_ns() < end &&
           rig.engine.failures().state(0) != DeviceStatus::DEMOTED) {
        rig.run_for(SECOND);
    }
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
    rig.host.epochs[0] = rig.engine.failures().epoch(0);
}

TEST(EngineReadNow, AFailedProbeLeavesTheBackOffAndTheNextProbe) {
    // PR 219 S1 (R-12): an operator's READ_NOW never pushes the automatic
    // recovery out. The unit's next probe is due when it was.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    const std::int64_t due = rig.engine.failures().probe_due_ns(0);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.engine.failures().probe_due_ns(0), due);
    EXPECT_EQ(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
}

TEST(EngineReadNow, TheWaitForTheAnswerEndsAtTheExpiry) {
    // 8.7 (PR 219 S1): a device time-out of 2 s, an expiry 300 ms away:
    // the result comes at the expiry, never after it.
    CompiledChannel channel = channel_of(1);
    channel.devices[0].failure.timeout_ns = 2 * SECOND;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.fault(1, SimBus::Fault::SILENT);
    EngineOrder order = rig.read_now(1);
    order.expiry_ns = rig.clock.monotonic_ns() + 300 * MILLISECOND;
    rig.engine.add_order(order);
    rig.run_for(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_LE(rig.host.ended_at.back(), order.expiry_ns);
}

TEST(EngineReadNow, ASendThatFailedIsCommFailWithNothingSent) {
    // PR 219 S5: sent only once a byte left.
    Rig rig(channel_of(1));
    rig.start();
    rig.transport.failed_sends(1);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_FALSE(rig.end().sent);
}

TEST(EngineReadNow, TheProbeSpacingHoldsUntilItsTenthSecond) {
    // 8.14 at its boundary: BUSY 9.5 s after the probe's send, sent again
    // at exactly 10 s.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.requests_to(1, from), 1U);
    const std::int64_t sent = rig.bus.log().at(from).time_ns;
    rig.run_until(sent + 9'500 * MILLISECOND);
    rig.engine.add_order(rig.read_now(2));
    rig.run_for(MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::BUSY));
    // The simulated clock stops a nanosecond past the time it runs to.
    rig.run_until(sent + 10 * SECOND - 1);
    ASSERT_EQ(rig.clock.monotonic_ns(), sent + 10 * SECOND);
    const std::size_t again = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(3));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(rig.requests_to(1, again), 1U);
}

TEST(EngineReadNow, AProbeOfADeviceWhoseEpochMovedIsRefused) {
    // The gate: DEMOTED with the epoch check 8 read is a probe; a moved
    // epoch is refused with nothing sent.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    EngineOrder order = rig.read_now(1);
    order.epoch += 1;
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(order);
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer.status, SCADA_RESULT_REJECTED);
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

TEST(EngineReadNow, AProbeWaitsAtMostOneSecond) {
    // 7.4: the probe's time-out is the device's, at most 1 s.
    CompiledChannel channel = channel_of(1);
    channel.devices[0].failure.timeout_ns = 3 * SECOND;
    Rig rig(std::move(channel));
    rig.start();
    demote_within(rig, 60 * SECOND);
    const std::int64_t added = rig.clock.monotonic_ns();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(5 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_LE(rig.host.ended_at.back() - added, SECOND + 10 * MILLISECOND);
}

TEST(EngineReadNow, ABusyProbeRecoversTheDeviceAndCountsNothing) {
    // 7.4 (the lead's ruling on PR 219, item 5): a busy answer proves the
    // device is there. The probe is answered REJECTED BUSY and recovers the
    // device to INITIALISING; busy is no failure, so nothing counts toward
    // demotion.
    Rig rig(channel_of(1));
    rig.start();
    demote(rig);
    rig.bus.fault(1, SimBus::Fault::BUSY);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(MILLISECOND * 10);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::BUSY, BUSY_CODE));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.engine.failures().state(0), DeviceStatus::INITIALISING);
    EXPECT_EQ(rig.engine.failures().failures(0), 0U);
}

TEST(EngineReadNow, ExpiryAtTheSendIsExpiredAndJustBeforeItIsSent) {
    // At or after its expiry nothing is sent (8.7): EXPIRED. One
    // nanosecond before, it is sent.
    Rig rig(channel_of(1));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    EngineOrder late = rig.read_now(1);
    late.expiry_ns = rig.clock.monotonic_ns();
    rig.engine.add_order(late);
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_EQ(rig.requests_to(1, from), 0U);
    EngineOrder just = rig.read_now(2);
    just.expiry_ns = rig.clock.monotonic_ns() + 1;
    rig.engine.add_order(just);
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.requests_to(1, from), 1U);
}

TEST(EngineReadNow, ARefusalAsAWholeSendsTheSplitFormOnce) {
    // 6.3 met by the READ_NOW itself: points 0 and 1 in one request of the
    // slow group, register 1 taken off the device after the start. The
    // READ_NOW of point 0 is refused as a whole; its split form, sent once,
    // reads it (Q2: not a retry). One of point 1 sends its own split form,
    // refused too: ABSENT, answered OK. A third, of point 1, sends nothing.
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, 2)}},
        ReadRules{.max_units = 64});
    channel.devices[0].failure = channel_of(1).devices[0].failure;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.unmap(1, 0, 1);
    rig.bus.set(1, 0, 0, 44);
    std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1, 0, 0));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    ASSERT_EQ(rig.requests_to(1, from), 2U);  // the whole, then the form
    EXPECT_EQ(rig.bus.log().at(from).count, 2U);
    EXPECT_EQ(rig.bus.log().back().count, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 44);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(2, 0, 1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.requests_to(1, from), 1U);  // its form, refused
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);  // ABSENT
    from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(3, 0, 1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.requests_to(1, from), 0U);  // ABSENT already
}

TEST(EngineReadNow, TheSplitFormIsNotSentPastTheExpiry) {
    // The C++ re-check of PR 219, X8: the refusal as a whole comes back
    // after the expiry; the split form is not sent (8.7). The device
    // answered, so the READ_NOW is OK; nothing is published.
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, 2)}},
        ReadRules{.max_units = 64});
    channel.devices[0].failure = channel_of(1).devices[0].failure;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.unmap(1, 0, 1);
    const std::size_t from = rig.bus.log().size();
    const std::size_t published = rig.tags.history().size();
    EngineOrder order = rig.read_now(1, 0, 0);
    order.expiry_ns = rig.clock.monotonic_ns() + LATENCY;  // a round trip
    rig.engine.add_order(order);
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.requests_to(1, from), 1U);  // the whole only
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.tags.history().size(), published);  // nothing published
}

TEST(EngineReadNow, AnAbsentAnswerMakesThePointsOfTheRequestAbsent) {
    // The C++ re-check of PR 219, R20: an answer that the points are not on
    // the device (not a refusal as a whole) writes them ABSENT: BAD, the
    // READ_NOW answered OK.
    Rig rig(channel_of(1, 2));
    rig.start();
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    const int before = rig.tags.point(0, 0).writes;
    rig.bus.fault(1, SimBus::Fault::ABSENT);
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.tags.point(0, 0).writes, before + 1);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
}

TEST(EngineReadNow, AChainOfAPlanThatSetsOnlyChainedIsNotRead) {
    // The C++ re-check of PR 219: a protocol's own plan sets `chained` on a
    // chain's head and nothing on its last; neither part is read alone.
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, 2)}},
        ReadRules{});
    channel.devices[0].failure = channel_of(1).devices[0].failure;
    ReadPlan& plan = channel.devices[0].plan;
    ASSERT_EQ(plan.by_group[2].size(), 2U);
    for (Request& request : plan.requests) {
        request.chain_member = false;
    }
    plan.requests[plan.by_group[2][0]].chained = true;
    plan.probe.reset();  // neither may read part of a chain (6.5)
    plan.keepalive.reset();
    Rig rig(std::move(channel));
    rig.start();
    for (const std::uint32_t point : {0U, 1U}) {
        const std::size_t from = rig.bus.log().size();
        rig.engine.add_order(rig.read_now(point + 1, 0, point));
        rig.run_for(50 * MILLISECOND);
        ASSERT_EQ(rig.host.ends.size(), point + 1);
        EXPECT_EQ(rig.end().answer,
                  of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED))
            << point;
        EXPECT_EQ(rig.requests_to(1, from), 0U) << point;
    }
}

TEST(EngineReadNow, ARefusalOfARequestWithNoSplitFormMakesItAbsent) {
    // A one-point request refused: ABSENT samples (5.2), answered OK; the
    // next READ_NOW of it sends nothing.
    Rig rig(channel_of(1, 2));
    rig.start();
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.unmap(1, 0, 0);
    std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.requests_to(1, from), 1U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(2));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.requests_to(1, from), 0U);
}

// The answer to a READ_NOW of `point` of a channel whose one device unit 1
// has `points`, planned within `rules`; and the requests it sent.
std::pair<Answer, std::size_t> read_now_of(const std::vector<PointSpec>& points,
                                           const ReadRules& rules,
                                           std::uint32_t point) {
    CompiledChannel channel =
        make_channel({{.name = "d1", .unit_id = 1, .points = points}}, rules);
    channel.devices[0].failure = channel_of(1).devices[0].failure;
    Rig rig(std::move(channel));
    rig.run_for(SECOND / 2);
    rig.host.epochs[0] = rig.engine.failures().epoch(0);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.read_now(1, 0, point));
    rig.run_for(50 * MILLISECOND);
    EXPECT_EQ(rig.host.ends.size(), 1U);
    return {rig.host.ends.empty() ? Answer{} : rig.end().answer,
            rig.requests_to(1, from)};
}

// True when a request of `plan` that reads `point` has `flag` set.
bool read_by(const ReadPlan& plan, std::uint32_t point, bool Request::*flag) {
    return std::any_of(
        plan.requests.begin(), plan.requests.end(), [&](const Request& one) {
            return one.*flag && std::find(one.points.begin(), one.points.end(),
                                          point) != one.points.end();
        });
}

TEST(EngineReadNow, ANormalPointThePlannerMergedWithASideEffectIsNotRead) {
    // B1 on a plan the planner built: register 32 adjoins a side-effect
    // range 30..31 and is merged into its request (6.6).
    ReadRules rules{.max_units = 64};
    rules.ranges = {ReadRange{.kind = ReadRange::Kind::SIDE_EFFECT,
                              .space = 0,
                              .unit_id = 1,
                              .first = 30,
                              .last = 31}};
    const std::vector<PointSpec> points{PointSpec{.first = 31, .group = 2},
                                        PointSpec{.first = 32, .group = 2}};
    const CompiledChannel planned =
        make_channel({{.name = "d1", .unit_id = 1, .points = points}}, rules);
    ASSERT_TRUE(read_by(planned.devices[0].plan, 1, &Request::side_effect));
    const auto [answer, sent] = read_now_of(points, rules, 1);
    EXPECT_EQ(answer, of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    EXPECT_EQ(sent, 0U);
}

TEST(EngineReadNow, NoPointOfAChainThePlannerBuiltIsRead) {
    // B2 on a plan the planner built: point 0 at 0 with its companion at
    // 100, 4 units a request, is a chain of two; neither part is read.
    const ReadRules rules{.max_units = 4};
    const std::vector<PointSpec> points{
        PointSpec{.first = 0, .group = 2, .companions = {1}},
        PointSpec{.first = 100, .group = 2}};
    const CompiledChannel planned =
        make_channel({{.name = "d1", .unit_id = 1, .points = points}}, rules);
    ASSERT_TRUE(read_by(planned.devices[0].plan, 0, &Request::chained));
    for (const std::uint32_t point : {0U, 1U}) {
        const auto [answer, sent] = read_now_of(points, rules, point);
        EXPECT_EQ(answer, of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED))
            << point;
        EXPECT_EQ(sent, 0U) << point;
    }
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
