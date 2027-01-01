// The channel engine over the loopback (driver interface contract 7.1 to
// 7.5; conformance tests 15, 16, 17, the dead-device part of 12, and the
// gateway and busy parts of 19). The bus answers after a fixed latency on
// an injected clock; faults are set per unit.

#include "scada/driver/channel_engine.h"
#include "channel_builder.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/timing.h"
#include "scada/driver/transport.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the addresses, counts and times are the test data, each worked out by hand beside the rule it checks

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint64_t LARGE = 64;
constexpr std::uint32_t FAST = 0;
constexpr std::uint32_t NORMAL = 1;
constexpr std::uint32_t SLOW = 2;
using Fault = SimBus::Fault;
using Flag = tag::QualityFlag;

SimBus bus_of_units(std::uint8_t units) {
    SimBus bus;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        bus.map(unit, 0, 0, 199);
    }
    return bus;
}

FailureRules quick_failure(std::uint8_t retries, std::uint8_t demote_after) {
    return FailureRules{.timeout_ns = 100 * MILLISECOND,
                        .write_timeout_ns = 100 * MILLISECOND,
                        .retries = retries,
                        .demote_after = demote_after,
                        .backoff_ns = SECOND,
                        .backoff_max_ns = 4 * SECOND};
}

// A channel of `units` devices of one point each (unit ids 1 to `units`,
// register 0), all with `rules`, on `transport`.
CompiledChannel channel_of(std::uint8_t units, const FailureRules& rules,
                           TransportKind transport,
                           std::uint32_t group = FAST) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, group)});
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = LARGE});
    channel.transport = transport;
    channel.connection.reconnect_min_ns = SECOND;
    channel.connection.reconnect_max_ns = 8 * SECOND;
    for (CompiledDevice& device : channel.devices) {
        device.failure = rules;
    }
    return channel;
}

// The requests unit `unit` received.
std::size_t requests_of(const SimBus& bus, std::uint8_t unit) {
    return static_cast<std::size_t>(std::count_if(
        bus.log().begin(), bus.log().end(),
        [&](const LoggedRequest& request) { return request.unit_id == unit; }));
}

// The requests of every unit sent before `time_ns`.
std::size_t requests_before(const SimBus& bus, std::int64_t time_ns) {
    return static_cast<std::size_t>(std::count_if(
        bus.log().begin(), bus.log().end(), [&](const LoggedRequest& request) {
            return request.time_ns < time_ns;
        }));
}

std::vector<std::int64_t> times_of(const SimBus& bus, std::uint8_t unit) {
    std::vector<std::int64_t> out;
    for (const LoggedRequest& request : bus.log()) {
        if (request.unit_id == unit) {
            out.push_back(request.time_ns);
        }
    }
    return out;
}

// The longest time between two requests of `times` from `after_ns` on.
std::int64_t longest_gap_after(const std::vector<std::int64_t>& times,
                               std::int64_t after_ns) {
    std::int64_t worst = 0;
    for (std::size_t index = 1; index < times.size(); ++index) {
        if (times[index - 1] > after_ns) {
            worst = std::max(worst, times[index] - times[index - 1]);
        }
    }
    return worst;
}

// Everything one test drives: its parts are what the tests look at.
// NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test rig whose parts are its interface
struct Rig {
    explicit Rig(CompiledChannel compiled, std::uint8_t units)
        : channel(std::move(compiled)),
          bus(bus_of_units(units)),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, tags) {}

    void run_until(std::int64_t end_ns) {
        (void)run_engine(engine, clock, end_ns);
    }
    [[nodiscard]] DeviceStatus state(std::uint32_t device) const {
        return engine.failures().state(device);
    }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    ChannelEngine engine;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// The device is CONNECTING and its point BAD with COMM_FAIL.
bool connecting_with_comm_fail(const Rig& rig, std::uint32_t device) {
    return rig.state(device) == DeviceStatus::CONNECTING &&
           rig.tags.point(device, 0).quality == tag::Quality::BAD &&
           rig.tags.has_flag(device, 0, Flag::COMM_FAIL);
}

// --- Conformance test 15: demotion, probes, recovery ----------------------

TEST(ChannelEngine, ADeadDeviceIsDemotedAfterItsRetriesAndProbedThenRecovers) {
    // Serial, retries 2, demote_after 3: three requests of three attempts
    // each, then DEMOTED with its point BAD and COMM_FAIL. Probes follow at
    // 1 s, 2 s, 4 s (backoff doubling to 4 s); the unit comes back, a probe
    // answers, and the device is polled again and RUNNING.
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    ASSERT_TRUE(rig.engine.status().ok());
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.engine.counts().retries, 6U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    const std::size_t before_probes = requests_of(rig.bus, 1);
    EXPECT_EQ(before_probes, 9U);
    const std::int64_t demoted_at =
        times_of(rig.bus, 1).back() + 100 * MILLISECOND;
    // Probes only, each a back-off after the last failed one: 1, 2, then 4
    // s (the maximum), each failing after its 100 ms time-out.
    rig.run_until(demoted_at + 7 * SECOND + 400 * MILLISECOND);
    const std::vector<std::int64_t> sent = times_of(rig.bus, 1);
    ASSERT_EQ(sent.size(), before_probes + 3);
    EXPECT_GE(sent[9] - demoted_at, SECOND);
    EXPECT_GE(sent[10] - sent[9], 2 * SECOND + 100 * MILLISECOND);
    EXPECT_GE(sent[11] - sent[10], 4 * SECOND + 100 * MILLISECOND);
    rig.bus.fault(1, Fault::NONE);
    rig.bus.set(1, 0, 0, 42);
    rig.run_until(sent[11] + 5 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 42);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

TEST(ChannelEngine, TimeOutsWithinStartupGraceDoNotCount) {
    FailureRules rules = quick_failure(0, 1);
    rules.startup_grace_ns = SECOND;
    Rig rig(channel_of(1, rules, TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(900 * MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::INITIALISING);
    EXPECT_GT(requests_of(rig.bus, 1), 3U);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
}

TEST(ChannelEngine, ATimeOutWithinStartupGraceLeavesItsRequestAnswering) {
    // D-283: a request is failing (3b) only when 7.4 counts its failure.
    // Within startup_grace no time-out counts, so the request stays in 3a
    // (the C++ review of PR 392: marking it failing at every failed attempt
    // survived the tests); the first counted one after the grace makes it
    // failing.
    FailureRules rules = quick_failure(0, 5);
    rules.startup_grace_ns = SECOND;
    Rig rig(channel_of(1, rules, TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    bool failing_in_grace = false;
    while (rig.clock.monotonic_ns() < 900 * MILLISECOND) {
        rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
        failing_in_grace =
            failing_in_grace || rig.engine.scheduler().failing(0, 0);
    }
    ASSERT_GT(requests_of(rig.bus, 1), 3U);  // time-outs, none counted
    EXPECT_EQ(rig.engine.failures().failure_count(0), 0U);
    EXPECT_FALSE(failing_in_grace);
    bool failing_after = false;
    while (!failing_after && rig.clock.monotonic_ns() < 2 * SECOND) {
        rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
        failing_after = rig.engine.scheduler().failing(0, 0);
    }
    EXPECT_TRUE(failing_after);
    EXPECT_GT(rig.engine.failures().failure_count(0), 0U);
}

TEST(ChannelEngine, DevicesSharingAUnitIdShareTheirCount) {
    // Two slices of one dead unit, demote_after 2: two failed requests in
    // all, one of each slice, demote both.
    CompiledChannel two =
        make_channel({{.name = "a", .unit_id = 1, .points = adjacent(0, 1)},
                      {.name = "b", .unit_id = 1, .points = adjacent(10, 1)}},
                     ReadRules{.max_units = LARGE});
    two.transport = TransportKind::SERIAL;
    for (CompiledDevice& device : two.devices) {
        device.failure = quick_failure(0, 2);
    }
    Rig rig(std::move(two), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(300 * MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    EXPECT_EQ(requests_of(rig.bus, 1), 2U);
}

// --- Conformance test 16: a lost connection; reconnect back-off -----------

TEST(ChannelEngine, ALostConnectionFailsEveryDeviceAtOnce) {
    Rig rig(channel_of(2, quick_failure(2, 3), TransportKind::TCP), 2);
    rig.run_until(300 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    ASSERT_EQ(rig.tags.point(1, 0).quality, tag::Quality::GOOD);
    const std::uint64_t requests = rig.engine.counts().requests;
    rig.transport.close_by_peer();
    rig.run_until(400 * MILLISECOND);
    EXPECT_TRUE(connecting_with_comm_fail(rig, 0));
    EXPECT_TRUE(connecting_with_comm_fail(rig, 1));
    // No retries spent, and no request sent: the engine asks the transport
    // before a write and at each boundary (7.3 "Idle close").
    EXPECT_EQ(rig.engine.counts().requests, requests);
    EXPECT_EQ(rig.engine.counts().retries, 0U);
}

TEST(ChannelEngine, ARefusedConnectionIsConnectingWithCommFail) {
    // Three refused connects: CONNECTING with COMM_FAIL, retried after 1,
    // 2 and 4 s (doubling from `min`), then connected.
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.transport.refuse_connects(3, 10 * MILLISECOND);
    rig.run_until(500 * MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::CONNECTING);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    rig.run_until(8 * SECOND);
    EXPECT_EQ(
        rig.transport.connect_times(),
        (std::vector<std::int64_t>{0, 1010 * MILLISECOND, 3020 * MILLISECOND,
                                   7030 * MILLISECOND}));
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
}

TEST(ChannelEngine, TheBackOffResetsAfterTheFirstValidAnswerNotAfterConnect) {
    // A peer that accepts and closes at once, twice: the reconnects wait 1 s
    // then 2 s, since no answer came. After an answer, the next loss
    // reconnects after `min` (1 s) again.
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.transport.close_on_connect(2);
    rig.run_until(4 * SECOND);
    EXPECT_EQ(rig.transport.connect_times(),
              (std::vector<std::int64_t>{0, SECOND, 3 * SECOND}));
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);  // answered: reset
    rig.transport.close_by_peer();
    const std::int64_t closed_at = rig.clock.monotonic_ns();
    rig.run_until(closed_at + 2 * SECOND);
    ASSERT_EQ(rig.transport.connect_times().size(), 4U);
    // Lost at the next poll after the close, then 1 s.
    EXPECT_LE(rig.transport.connect_times()[3] - closed_at,
              SECOND + FAST_PERIOD);
}

// --- 7.3: closes the driver makes itself ----------------------------------

TEST(ChannelEngine, ABrokenFrameOnTcpClosesAndAQuickReconnectKeepsTheTags) {
    // Unit 2 answers garbage once: an abortive close, an immediate
    // reconnect, and unit 1's tags and state are kept (R-17).
    Rig rig(channel_of(2, quick_failure(2, 3), TransportKind::TCP), 2);
    rig.run_until(300 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    const int writes = rig.tags.point(0, 0).writes;
    rig.bus.fault(2, Fault::GARBAGE);
    rig.run_until(450 * MILLISECOND);
    rig.bus.fault(2, Fault::NONE);
    rig.run_until(700 * MILLISECOND);
    EXPECT_GE(rig.transport.abortive_closes(), 1);
    EXPECT_EQ(rig.engine.counts().resumed,
              static_cast<std::uint64_t>(rig.transport.abortive_closes()));
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_GT(rig.tags.point(0, 0).writes, writes);
}

TEST(ChannelEngine, ARunOfTimeOutsOverEveryUnitClosesTheConnection) {
    // TCP, every unit silent (a dead gateway), lost_after_timeouts 3,
    // demote_after 3: the third time-out closes the connection and nobody
    // is demoted (D-139).
    Rig rig(channel_of(2, quick_failure(0, 3), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(250 * MILLISECOND);
    EXPECT_GE(rig.engine.counts().own_closes, 1U);
    EXPECT_NE(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_NE(rig.state(1), DeviceStatus::DEMOTED);
}

// A one-device channel on `transport` whose point lies in a side-effect
// range of the slow poll group, its unit silent for 500 ms: what became of
// the lost read.
struct LostSideEffect {
    std::size_t requests = 0;
    std::uint64_t retries = 0;
    int abortive_closes = 0;
    std::uint64_t own_closes = 0;
    EventRecord lost;  // the device's SIDE_EFFECT_LOST, count 0 if none
};

// One read of a range of unit 1, a side effect unless `side_effect` is
// false, ended by `fault` and by what `arm` makes the transport do.
LostSideEffect read_a_range(TransportKind transport, Fault fault,
                            bool side_effect,
                            void (*arm)(SimTransport&) = nullptr) {
    ReadRules rules{.max_units = LARGE};
    if (side_effect) {
        rules.ranges = {ReadRange{.kind = ReadRange::Kind::SIDE_EFFECT,
                                  .unit_id = 1,
                                  .first = 0,
                                  .last = 0}};
    }
    CompiledChannel side = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, SLOW)}}, rules);
    side.transport = transport;
    side.devices[0].failure = quick_failure(2, 3);
    Rig rig(std::move(side), 1);
    rig.bus.fault(1, fault);
    if (arm != nullptr) {
        arm(rig.transport);
    }
    rig.run_until(500 * MILLISECOND);
    LostSideEffect lost{.requests = requests_of(rig.bus, 1),
                        .retries = rig.engine.counts().retries,
                        .abortive_closes = rig.transport.abortive_closes(),
                        .own_closes = rig.engine.counts().own_closes,
                        .lost = {}};
    (void)rig.engine.take_event(0, DeviceEvent::SIDE_EFFECT_LOST, lost.lost);
    return lost;
}

LostSideEffect lose_a_side_effect_read(TransportKind transport,
                                       Fault fault = Fault::SILENT) {
    return read_a_range(transport, fault, true);
}

TEST(ChannelEngine, ALostSideEffectReadOnTcpClosesAndIsNotReadAgain) {
    // Conformance test 14's last clause: a lost answer to a side-effect read
    // is not followed by a second read; on tcp the connection closes.
    const LostSideEffect lost = lose_a_side_effect_read(TransportKind::TCP);
    EXPECT_EQ(lost.requests, 1U);
    EXPECT_EQ(lost.retries, 0U);
    EXPECT_EQ(lost.abortive_closes, 1);
    // D-322, round 1: the device may have cleared its flags; logged too.
    EXPECT_EQ(lost.lost.count, 1U);
}

TEST(ChannelEngine, ABrokenSideEffectAnswerOnTcpClosesForTheStreamAndIsLost) {
    // D-322, round 1: the device answered, so its flags are cleared; the
    // loss is logged. The close is the stream's for any broken frame
    // (7.3), counted once, not a second one for the side effect.
    const LostSideEffect lost =
        lose_a_side_effect_read(TransportKind::TCP, Fault::GARBAGE);
    EXPECT_EQ(lost.requests, 1U);
    EXPECT_EQ(lost.retries, 0U);
    EXPECT_EQ(lost.own_closes, 1U);
    EXPECT_EQ(lost.lost.count, 1U);
    EXPECT_EQ(lost.lost.lost, (LostRange{.space = 0, .first = 0, .last = 0}));
}

TEST(ChannelEngine, ALostSideEffectReadOverAGatewayClosesToo) {
    // D-322 (the committee's ruling on #459): on rtu_over_tcp the time-out
    // closes the stream to the gateway too, abortively, as on tcp; the read
    // is not tried again.
    const LostSideEffect lost =
        lose_a_side_effect_read(TransportKind::RTU_OVER_TCP);
    EXPECT_EQ(lost.requests, 1U);
    EXPECT_EQ(lost.retries, 0U);
    EXPECT_EQ(lost.abortive_closes, 1);
    EXPECT_EQ(lost.own_closes, 1U);
    // Closed, and logged as lost: the gateway may have passed the request
    // on, and the device cleared its flags (D-322, round 1).
    EXPECT_EQ(lost.lost.count, 1U);
    EXPECT_EQ(lost.lost.lost, (LostRange{.space = 0, .first = 0, .last = 0}));
}

TEST(ChannelEngine, ABrokenSideEffectAnswerOverAGatewayClosesNothing) {
    // A broken frame on rtu_over_tcp is discarded as on a serial line
    // (7.2), the stream kept, and a side-effect read is still not tried
    // again; the device answered, so its flags are cleared: logged as lost
    // (D-322, round 1).
    const LostSideEffect lost =
        lose_a_side_effect_read(TransportKind::RTU_OVER_TCP, Fault::GARBAGE);
    EXPECT_EQ(lost.requests, 1U);
    EXPECT_EQ(lost.retries, 0U);
    EXPECT_EQ(lost.abortive_closes, 0);
    EXPECT_EQ(lost.own_closes, 0U);
    EXPECT_EQ(lost.lost.count, 1U);
}

TEST(ChannelEngine, ALostSideEffectReadOnASerialLineIsCountedWithItsRange) {
    // D-322: on a line nothing can be closed; the time-out is counted as a
    // SIDE_EFFECT_LOST of the device, with the lost request's space and
    // addresses, for `driver-side-effect-lost`.
    const LostSideEffect lost = lose_a_side_effect_read(TransportKind::SERIAL);
    EXPECT_EQ(lost.own_closes, 0U);
    EXPECT_EQ(lost.lost.count, 1U);
    EXPECT_TRUE(lost.lost.has_details);
    EXPECT_EQ(lost.lost.lost, (LostRange{.space = 0, .first = 0, .last = 0}));
}

TEST(ChannelEngine, ABrokenSideEffectAnswerOnASerialLineIsCountedLost) {
    // D-322, round 1: the device answered, so its flags are cleared; a
    // broken answer is a lost read too, with its range, and nothing closes.
    const LostSideEffect lost =
        lose_a_side_effect_read(TransportKind::SERIAL, Fault::GARBAGE);
    EXPECT_EQ(lost.own_closes, 0U);
    EXPECT_EQ(lost.retries, 0U);
    EXPECT_EQ(lost.lost.count, 1U);
    EXPECT_EQ(lost.lost.lost, (LostRange{.space = 0, .first = 0, .last = 0}));
}

TEST(ChannelEngine, AnUnreachableUnitBehindAGatewayIsNoLostSideEffect) {
    // D-322: a gateway's answer that it cannot reach the unit is a valid
    // frame; the device never got the request, so nothing is logged lost.
    const LostSideEffect lost = lose_a_side_effect_read(
        TransportKind::RTU_OVER_TCP, Fault::UNREACHABLE);
    EXPECT_GE(lost.requests, 1U);
    EXPECT_EQ(lost.lost.count, 0U);
}

TEST(ChannelEngine, AGatewaysSilentUnitIsALostSideEffect) {
    // D-386 (c76.1): a gateway's TARGET_SILENT says it passed the request
    // on and the unit did not answer; the unit may have read and cleared
    // its flags, so the loss is logged with its range. As R-19 for reads,
    // the connection is kept.
    for (const TransportKind transport :
         {TransportKind::RTU_OVER_TCP, TransportKind::TCP}) {
        SCOPED_TRACE(static_cast<int>(transport));
        const LostSideEffect lost =
            lose_a_side_effect_read(transport, Fault::TARGET_SILENT);
        EXPECT_EQ(lost.retries, 0U);
        EXPECT_EQ(lost.own_closes, 0U);
        EXPECT_GE(lost.lost.count, 1U);
        EXPECT_EQ(lost.lost.lost,
                  (LostRange{.space = 0, .first = 0, .last = 0}));
    }
}

TEST(ChannelEngine, AGatewaysSilentUnitOnAPlainReadIsNoLostSideEffect) {
    // D-386: only a side-effect read is lost.
    const LostSideEffect lost =
        read_a_range(TransportKind::RTU_OVER_TCP, Fault::TARGET_SILENT, false);
    EXPECT_GE(lost.requests, 1U);
    EXPECT_EQ(lost.lost.count, 0U);
}

TEST(ChannelEngine, AConnectionClosedAfterAWholeSendIsALostSideEffect) {
    // D-386 (c76.2): the peer closes while the read waits; `write` had
    // taken the whole request, so the device may have cleared its flags.
    // Logged once, with its range, as the channel is lost (7.3).
    const LostSideEffect lost =
        read_a_range(TransportKind::TCP, Fault::NONE, true,
                     [](SimTransport& transport) { transport.empty_read(); });
    EXPECT_EQ(lost.lost.count, 1U);
    EXPECT_EQ(lost.lost.lost, (LostRange{.space = 0, .first = 0, .last = 0}));
}

TEST(ChannelEngine, AConnectionClosedAfterAWholeSendOfAPlainReadIsNoLoss) {
    const LostSideEffect lost =
        read_a_range(TransportKind::TCP, Fault::NONE, false,
                     [](SimTransport& transport) { transport.empty_read(); });
    EXPECT_GE(lost.requests, 1U);
    EXPECT_EQ(lost.lost.count, 0U);
}

TEST(ChannelEngine, ASideEffectReadNotSentWholeIsNoLoss) {
    // D-386, the committee's ruling: "sent whole" means `write` took the
    // whole request. A send that failed, one taken in part, and a peer
    // that had closed before the write lose nothing.
    for (void (*arm)(SimTransport&) :
         {+[](SimTransport& transport) { transport.failed_sends(1); },
          +[](SimTransport& transport) { transport.partial_sends(1); },
          +[](SimTransport& transport) { transport.close_by_peer(); }}) {
        const LostSideEffect lost =
            read_a_range(TransportKind::TCP, Fault::NONE, true, arm);
        EXPECT_EQ(lost.lost.count, 0U);
    }
}

TEST(ChannelEngine, ALostSideEffectReadOnASerialLineIsNotReadAgain) {
    // The same on a serial line, where nothing closes: one read per poll,
    // no retry (6.6), however many `retries` the device has.
    ReadRules rules{.max_units = LARGE};
    rules.ranges = {ReadRange{.kind = ReadRange::Kind::SIDE_EFFECT,
                              .unit_id = 1,
                              .first = 0,
                              .last = 0}};
    CompiledChannel side = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1)}}, rules);
    side.transport = TransportKind::SERIAL;
    side.devices[0].failure = quick_failure(2, 10);
    Rig rig(std::move(side), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(FAST_PERIOD * 3 - MILLISECOND);  // polls at 0, 200, 400
    EXPECT_EQ(requests_of(rig.bus, 1), 3U);
    EXPECT_EQ(rig.engine.counts().retries, 0U);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);  // nothing to close
}

TEST(ChannelEngine, AReadThatTimesOutIsRetriedWithinItsTurn) {
    // retries 2: a silent unit gets three attempts for one request, each
    // after the last one's 100 ms time-out and the 20 ms quiet time, and
    // the request counts once.
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(345 * MILLISECOND);
    EXPECT_EQ(
        times_of(rig.bus, 1),
        (std::vector<std::int64_t>{0, 120 * MILLISECOND, 240 * MILLISECOND}));
    EXPECT_EQ(rig.engine.counts().retries, 2U);
    EXPECT_EQ(rig.engine.failures().failures(0), 1U);
}

// --- 7.1, 7.2: retries and the serial quiet time --------------------------

TEST(ChannelEngine, ATimeOutOnASerialLineKeepsTheQuietTime) {
    // 19,200 bit/s 8E1: after unit 1 times out, no request to any unit for
    // the quiet time (20 ms here, the floor), measured from the deadline.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line = LineTiming{.bit_rate = 19200,
                              .bits_per_char = bits_per_char(8, true, 1)};
    Rig rig(std::move(channel), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(150 * MILLISECOND);
    const std::vector<std::int64_t> first = times_of(rig.bus, 1);
    const std::vector<std::int64_t> second = times_of(rig.bus, 2);
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());
    const std::int64_t deadline =
        first.front() + first_byte_deadline_ns(rig.channel.line, 0,
                                               REQUEST_BYTES,
                                               100 * MILLISECOND);
    EXPECT_GE(second.front(), deadline + margin_ns(rig.channel.line));
}

// --- Conformance test 12, the dead-device part: the probe budget ----------

TEST(ChannelEngine, DeadDevicesDoNotStarveALiveOne) {
    // Unit 1 live in the fast group (200 ms); units 2 to 6 dead, demoted
    // after one time-out each. From then on unit 1 keeps its period: a
    // probe (at most 100 ms here) goes only in its idle time.
    Rig rig(channel_of(6, quick_failure(0, 1), TransportKind::SERIAL), 6);
    for (std::uint8_t unit = 2; unit <= 6; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    rig.run_until(30 * SECOND);
    for (std::uint32_t device = 1; device < 6; ++device) {
        EXPECT_EQ(rig.state(device), DeviceStatus::DEMOTED);
    }
    const std::int64_t worst =
        longest_gap_after(times_of(rig.bus, 1), 2 * SECOND);
    // The period, plus at most one probe that was in flight when it fell
    // due, plus the quiet time after that probe's time-out.
    EXPECT_LE(worst, FAST_PERIOD + 100 * MILLISECOND + 3 * MILLISECOND +
                         MIN_MARGIN_NS);
    EXPECT_GT(requests_of(rig.bus, 2), 1U);  // probed
}

// Devices `first` to `end` (exclusive) are all DEMOTED.
bool all_demoted(const Rig& rig, std::uint32_t first, std::uint32_t end) {
    for (std::uint32_t device = first; device < end; ++device) {
        if (rig.state(device) != DeviceStatus::DEMOTED) {
            return false;
        }
    }
    return true;
}

// The requests the bus received that start at register `first`.
std::size_t reads_of(const SimBus& bus, std::uint32_t first) {
    return static_cast<std::size_t>(std::count_if(
        bus.log().begin(), bus.log().end(),
        [&](const LoggedRequest& request) { return request.first == first; }));
}

// The point's quality comes from each of its companions (CS 4.7): it is
// read from them, so a failed companion fails it (D-131).
void quality_from_companions(CompiledChannel& channel, std::uint32_t device,
                             std::uint32_t point) {
    PointRules& rules = channel.devices[device].points[point].rules;
    for (std::size_t slot = 0; slot < rules.companions.size(); ++slot) {
        rules.quality_rules.push_back(
            QualityRule{.companion = static_cast<std::uint8_t>(slot),
                        .entries = {},
                        .otherwise = {.quality = tag::Quality::GOOD}});
    }
}

// --- Conformance test 19, the gateway and busy parts ----------------------

TEST(ChannelEngine, AGatewayThatCannotReachAUnitDemotesThatUnitOnly) {
    Rig rig(channel_of(2, quick_failure(0, 2), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::UNREACHABLE);
    rig.run_until(SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.state(1), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
}

TEST(ChannelEngine, AGatewaysUnitThatDidNotAnswerIsUnreachableForReads) {
    // R-19 (D-182): TARGET_SILENT on a read is UNREACHABLE: that unit only
    // is demoted, and the connection kept.
    Rig rig(channel_of(2, quick_failure(0, 2), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::TARGET_SILENT);
    rig.run_until(SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.state(1), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
}

TEST(ChannelEngine, BusyAnswersNeverDemoteAndAreNotRetried) {
    // Conformance test 19, DI 7.4 and the lead's ruling on D-12: busy
    // neither fails nor answers, whatever `busy_retries` says; one request
    // per poll, no retry, no demotion, the tag untouched.
    FailureRules rules = quick_failure(2, 1);
    rules.busy_retries = 3;
    Rig rig(channel_of(1, rules, TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.fault(1, Fault::BUSY);
    rig.run_until(20 * FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), 20U);
    EXPECT_EQ(rig.engine.counts().retries, 0U);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

// --- Conformance tests 4 and 19: only COMM_FAIL counts --------------------

// After a good read, unit 1 answers every poll whatever `answer` makes it
// for 20 periods: true when the device stayed RUNNING with no failure
// counted and its point BAD without COMM_FAIL (5.2: the outcome's quality,
// not a failed answer).
::testing::AssertionResult answers_count_nothing(
    Rig& rig, const std::function<void(Rig&)>& answer) {
    rig.run_until(FAST_PERIOD - MILLISECOND);
    if (rig.tags.point(0, 0).quality != tag::Quality::GOOD) {
        return ::testing::AssertionFailure() << "no good read first";
    }
    answer(rig);
    rig.run_until(20 * FAST_PERIOD - MILLISECOND);
    if (requests_of(rig.bus, 1) != 20U) {
        return ::testing::AssertionFailure()
               << requests_of(rig.bus, 1) << " requests";
    }
    if (rig.state(0) != DeviceStatus::RUNNING ||
        rig.engine.failures().failures(0) != 0) {
        return ::testing::AssertionFailure()
               << "counted toward demotion: "
               << rig.engine.failures().failures(0) << " failures";
    }
    if (rig.tags.point(0, 0).quality != tag::Quality::BAD ||
        rig.tags.has_flag(0, 0, Flag::COMM_FAIL)) {
        return ::testing::AssertionFailure() << "not BAD without COMM_FAIL";
    }
    return ::testing::AssertionSuccess();
}

TEST(ChannelEngine, NoValueAndDeviceInvalidAnswersNeverDemote) {
    // Conformance test 4 (5.2): only COMM_FAIL counts toward demotion. A
    // device that answers every point "no value", or reports them invalid,
    // answered: demote_after 2 is never reached in 19 answers.
    for (const Fault fault : {Fault::NO_VALUE, Fault::VALUES_INVALID}) {
        Rig rig(channel_of(1, quick_failure(0, 2), TransportKind::TCP), 1);
        EXPECT_TRUE(answers_count_nothing(rig, [fault](Rig& each) {
            each.bus.fault(1, fault);
        })) << static_cast<int>(fault);
    }
}

TEST(ChannelEngine, ASentinelOnlyAnswerNeverDemotes) {
    // Conformance test 19: every value of the answer is an invalid marker
    // (CS 4.7) of action BAD. The answer counts as answered.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 2), TransportKind::TCP);
    constexpr std::uint16_t MARKER = 0xDEAD;
    channel.devices[0].points[0].rules.markers.push_back(
        InvalidMarker{.pattern = MARKER, .action = InvalidAction::BAD});
    Rig rig(std::move(channel), 1);
    EXPECT_TRUE(answers_count_nothing(
        rig, [](Rig& each) { each.bus.set(1, 0, 0, MARKER); }));
    EXPECT_GT(rig.engine.device_counts(0).sentinels, 0U);
}

// --- Conformance test 6: several samples of one point in one delivery ----

// The test protocol, with every sample of its answers delivered three times
// in a row, its raw number one higher each time: a device that answers with
// a buffer of a point's last three values (5.3).
class BurstProtocol final : public FrameProtocol {
public:
    static constexpr std::size_t SAMPLES = 3;

    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        return inner_.configure(config, out, errors);
    }
    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept override {
        return inner_.device_caps(device);
    }
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override {
        return inner_.point_caps(point);
    }
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& read_rules,
                              ReadPlan& out) const noexcept override {
        return inner_.plan(device, read_rules, out);
    }
    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept override {
        return inner_.encode(device, channel, request, attempt, out);
    }
    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override {
        return inner_.frame_state(request, attempt, received);
    }
    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& out) const noexcept override {
        std::array<DeliveredSample, 4> storage{};
        SampleSink once(storage);
        const DecodeResult result =
            inner_.decode(device, state, request, attempt, frame, once);
        for (const DeliveredSample& delivered : once.samples()) {
            RawSample sample = delivered.sample;
            for (std::size_t each = 0; each < SAMPLES; ++each) {
                (void)out.add(delivered.point, sample);
                ++sample.raw.pattern;
                ++sample.raw.number_u;
            }
        }
        return result;
    }

private:
    TestProtocol inner_;
};

TEST(ChannelEngine, SeveralSamplesOfOnePointInOneDeliveryAreWrittenInOrder) {
    // Conformance test 6: one answer delivers three samples of d1's polled
    // point (its device has two more points, in no group, so that the
    // engine's sink has room for three). Each sample is one write of the
    // point, in order: the tag writer writes each to the tag database, one
    // change entry per change (TD 6.2).
    const std::vector<PointSpec> points{
        PointSpec{.first = 0, .group = FAST},
        PointSpec{.first = 1, .group = std::nullopt},
        PointSpec{.first = 2, .group = std::nullopt}};
    CompiledChannel channel =
        make_channel({DeviceSpec{.name = "d1", .unit_id = 1, .points = points}},
                     ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 2);
    SimBus bus = bus_of_units(1);
    bus.set(1, 0, 0, 5);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const BurstProtocol protocol;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    (void)run_engine(engine, clock, FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(requests_of(bus, 1), 1U);
    std::vector<std::int64_t> written;
    for (const RecordingTags::Logged& logged : tags.history()) {
        if (logged.device == 0 && logged.point == 0) {
            written.push_back(logged.written.value);
        }
    }
    EXPECT_EQ(written, (std::vector<std::int64_t>{5, 6, 7}));
    EXPECT_EQ(tags.point(0, 0).quality, tag::Quality::GOOD);
}

// --- Conformance test 35: one dead unit behind a gateway of N --------------

constexpr std::array<std::uint8_t, 2> GATEWAY_SIZES{5, 20};

// True when no write of `device`'s point after its first GOOD one carried
// COMM_FAIL: the point never went bad between two reads (the review of
// PR 292).
bool never_comm_failed_after_its_first_read(const RecordingTags& tags,
                                            std::uint32_t device) {
    bool read = false;
    for (const RecordingTags::Logged& logged : tags.history()) {
        if (logged.device != device || logged.point != 0) {
            continue;
        }
        if (read && (logged.written.flags &
                     static_cast<std::uint16_t>(Flag::COMM_FAIL)) != 0) {
            return false;
        }
        read = read || logged.written.quality == tag::Quality::GOOD;
    }
    return read;
}

// The live units 1 to `units` - 1 of `rig` are RUNNING and GOOD, never
// COMM_FAIL after their first read, each read at its period after
// `from_ns` (no gap longer than a period and the dead unit's time-out), and
// the connection never closed.
::testing::AssertionResult live_units_kept(const Rig& rig, std::uint8_t units,
                                           std::int64_t from_ns) {
    constexpr std::int64_t SLACK = 100 * MILLISECOND;  // one time-out
    for (std::uint8_t unit = 1; unit < units; ++unit) {
        const std::uint32_t device = unit - 1U;
        if (rig.state(device) != DeviceStatus::RUNNING ||
            rig.tags.point(device, 0).quality != tag::Quality::GOOD ||
            rig.tags.has_flag(device, 0, Flag::COMM_FAIL) ||
            !never_comm_failed_after_its_first_read(rig.tags, device)) {
            return ::testing::AssertionFailure() << "unit " << int{unit};
        }
        const std::int64_t gap =
            longest_gap_after(times_of(rig.bus, unit), from_ns);
        if (gap > FAST_PERIOD + SLACK) {
            return ::testing::AssertionFailure()
                   << "unit " << int{unit} << " waited " << gap << " ns";
        }
    }
    if (rig.engine.counts().own_closes != 0 ||
        rig.engine.counts().losses != 0 || rig.transport.connects() != 1) {
        return ::testing::AssertionFailure() << "the connection was closed";
    }
    return ::testing::AssertionSuccess();
}

TEST(ChannelEngine, OneDeadUnitOfAGatewayOfNIsDemotedAlone) {
    // Conformance test 35 (7.3): N = 5 and N = 20 units on one TCP channel,
    // the last silent. The others stay GOOD at their periods, with no
    // reconnect; the dead unit is demoted by its own count.
    for (const std::uint8_t units : GATEWAY_SIZES) {
        Rig rig(channel_of(units, quick_failure(0, 3), TransportKind::TCP),
                units);
        rig.bus.fault(units, Fault::SILENT);
        rig.run_until(10 * SECOND);
        EXPECT_EQ(rig.state(units - 1U), DeviceStatus::DEMOTED) << int{units};
        EXPECT_TRUE(live_units_kept(rig, units, SECOND)) << int{units};
    }
}

TEST(ChannelEngine, ANoRouteUnitOfAGatewayOfNIsDemotedAndTheConnectionKept) {
    // Conformance test 35: the gateway answers "no route" for the last
    // unit; that unit is demoted and the connection never closes.
    for (const std::uint8_t units : GATEWAY_SIZES) {
        Rig rig(channel_of(units, quick_failure(0, 3), TransportKind::TCP),
                units);
        rig.bus.fault(units, Fault::UNREACHABLE);
        rig.run_until(10 * SECOND);
        EXPECT_EQ(rig.state(units - 1U), DeviceStatus::DEMOTED) << int{units};
        EXPECT_TRUE(live_units_kept(rig, units, SECOND)) << int{units};
    }
}

// Every unit of a gateway of `units` silent: at the first close, every unit
// has had its request and none is demoted.
::testing::AssertionResult closes_once_every_unit_timed_out(
    std::uint8_t units) {
    Rig rig(channel_of(units, quick_failure(0, 3), TransportKind::TCP), units);
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    while (rig.engine.counts().own_closes == 0 &&
           rig.clock.monotonic_ns() < 10 * SECOND) {
        rig.run_until(rig.clock.monotonic_ns() + MILLISECOND);
    }
    if (rig.engine.counts().own_closes != 1U) {
        return ::testing::AssertionFailure() << "no close";
    }
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        if (requests_of(rig.bus, unit) == 0 ||
            rig.state(unit - 1U) == DeviceStatus::DEMOTED) {
            return ::testing::AssertionFailure()
                   << "closed before unit " << int{unit} << " timed out";
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(ChannelEngine, ASilentGatewayOfNClosesOnceTheRunCoversEveryUnit) {
    // Conformance test 35: every unit silent. The connection is closed
    // once the run of time-outs has covered every unit (7.3), not before,
    // and nobody is demoted by then.
    for (const std::uint8_t units : GATEWAY_SIZES) {
        EXPECT_TRUE(closes_once_every_unit_timed_out(units)) << int{units};
    }
}

// --- Conformance test 17: STALE -------------------------------------------

TEST(ChannelEngine, StaleAfterMaxAgeClearedByTheNextGoodRead) {
    // A slow group (10 s) and `max_age` 2 s: read at 0, STALE at 2 s while
    // the worker is idle (it wakes for it), cleared by the read at 10 s.
    CompiledChannel channel =
        channel_of(1, quick_failure(2, 3), TransportKind::TCP, SLOW);
    channel.devices[0].points[0].rules.max_age_ns = 2 * SECOND;
    Rig rig(std::move(channel), 1);
    rig.run_until(SECOND);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::STALE));
    rig.run_until(2 * SECOND + 2 * MILLISECOND);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::STALE));
    rig.run_until(10 * SECOND + 10 * MILLISECOND);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::STALE));
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

// Whether write `write` of `tags` is inside one of its deliveries.
bool delivered(const RecordingTags& tags, std::size_t write) {
    const auto& deliveries = tags.deliveries();
    return std::any_of(deliveries.begin(), deliveries.end(),
                       [&](const auto& range) {
                           return write >= range.first && write < range.second;
                       });
}

// The STALE marks and GOOD values `tags` wrote, and the writes of either
// kind on the wrong side of a delivery: a mark inside one, a value outside.
struct Placement {
    std::size_t stale = 0;
    std::size_t good = 0;
    std::vector<std::size_t> misplaced;
};

Placement placement(const RecordingTags& tags) {
    Placement found;
    const auto& history = tags.history();
    for (std::size_t write = 0; write < history.size(); ++write) {
        const auto& written = history[write].written;
        const bool stale =
            (written.flags & static_cast<std::uint16_t>(Flag::STALE)) != 0;
        if (!stale && written.quality != tag::Quality::GOOD) {
            continue;
        }
        ++(stale ? found.stale : found.good);
        if (delivered(tags, write) == stale) {
            found.misplaced.push_back(write);
        }
    }
    return found;
}

// #293 (D-237): the samples of an answer are one delivery, and a write of
// the engine's own, a point going STALE, is in none: a tag writer keeps
// every sample of a delivery and coalesces the rest.
TEST(ChannelEngine, AnAnswerIsOneDeliveryAndAStaleWriteIsInNone) {
    CompiledChannel channel =
        channel_of(1, quick_failure(2, 3), TransportKind::TCP, SLOW);
    channel.devices[0].points[0].rules.max_age_ns = 2 * SECOND;
    Rig rig(std::move(channel), 1);
    rig.run_until(2 * SECOND + 2 * MILLISECOND);
    ASSERT_TRUE(rig.tags.has_flag(0, 0, Flag::STALE));
    EXPECT_FALSE(rig.tags.nested());
    const Placement found = placement(rig.tags);
    EXPECT_GT(found.good, 0U);
    EXPECT_GT(found.stale, 0U);
    EXPECT_EQ(found.misplaced, std::vector<std::size_t>{});
}

// --- PR 137 review: P1 a lost connection is never skipped -----------------

// True when every point of the first `devices` devices is BAD with
// COMM_FAIL.
bool all_comm_failed(const Rig& rig, std::uint32_t devices) {
    for (std::uint32_t device = 0; device < devices; ++device) {
        if (rig.tags.point(device, 0).quality != tag::Quality::BAD ||
            !rig.tags.has_flag(device, 0, Flag::COMM_FAIL)) {
            return false;
        }
    }
    return true;
}

// Steps `rig` a millisecond at a time until device `device` is out of
// CONNECTING, up to `limit_ns`: since D-375 a channel whose every unit is
// demoted reconnects by its probes' time-outs, so a fixed instant may fall
// between a close and the reconnect.
void run_until_connected(Rig& rig, std::uint32_t device,
                         std::int64_t limit_ns) {
    while (rig.state(device) == DeviceStatus::CONNECTING &&
           rig.clock.monotonic_ns() < limit_ns) {
        rig.run_until(rig.clock.monotonic_ns() + MILLISECOND);
    }
}

TEST(ChannelEngine, ThreeSilentUnitsBehindAnAcceptingPeerGoBad) {
    // TCP, three silent units behind a peer that accepts every connect,
    // demote_after 5: the run of time-outs loses the connection, the values
    // go bad, and the counts kept across reconnects demote the units.
    Rig rig(channel_of(3, quick_failure(0, 5), TransportKind::TCP), 3);
    for (std::uint8_t unit = 1; unit <= 3; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    rig.run_until(60 * SECOND);
    EXPECT_GT(rig.engine.counts().losses, 0U);
    EXPECT_TRUE(all_comm_failed(rig, 3));
    // Demoted, and DEMOTED again after each reconnect (7.4).
    run_until_connected(rig, 0, 120 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
}

TEST(ChannelEngine, AGatewayWithADeadBusKeepsTheConnectionAndDemotesAll) {
    // The gateway answers "did not respond" for every unit: a valid frame,
    // which empties the run, so the connection is never lost (the lead's
    // revised ruling on D-12, 7.3); each counts toward its unit's demotion,
    // with no retry. At 150 s every device is DEMOTED and no tag is GOOD.
    Rig rig(channel_of(3, quick_failure(2, 5), TransportKind::TCP), 3);
    for (std::uint8_t unit = 1; unit <= 3; ++unit) {
        rig.bus.fault(unit, Fault::UNREACHABLE);
    }
    rig.run_until(150 * SECOND);
    // One connect, never closed, the run empty.
    EXPECT_EQ(rig.engine.counts().connects + rig.engine.counts().own_closes +
                  rig.engine.failures().timeout_run(),
              1U);
    EXPECT_TRUE(all_demoted(rig, 0, 3));
    EXPECT_TRUE(all_comm_failed(rig, 3));
    EXPECT_EQ(rig.engine.counts().retries, 0U);  // never retried
}

TEST(ChannelEngine, AGatewayAnswerBetweenTimeOutsEmptiesTheRun) {
    // Unit 1 is dead, unit 2 behind a gateway that cannot reach it: the
    // gateway's answers keep emptying the run, so the time-outs of unit 1
    // never lose the connection (lost_after_timeouts 3).
    Rig rig(channel_of(2, quick_failure(0, 100), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.bus.fault(2, Fault::UNREACHABLE);
    rig.run_until(10 * SECOND);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    EXPECT_GT(rig.engine.counts().timeouts, 3U);
}

TEST(ChannelEngine, ASingleDeadUnitGoesBadAndIsDemotedAcrossReconnects) {
    // One dead unit, demote_after 10, lost_after_timeouts 3: every third
    // time-out loses the connection, the two before it count, and the count
    // survives the reconnects: demoted, and BAD long before 200 s.
    Rig rig(channel_of(1, quick_failure(0, 10), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(20 * SECOND);
    EXPECT_TRUE(all_comm_failed(rig, 1));
    rig.run_until(200 * SECOND);
    // Demoted, and DEMOTED again after each reconnect (7.4).
    run_until_connected(rig, 0, 260 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_TRUE(all_comm_failed(rig, 1));
}

// --- An all-demoted channel reconnects by its probes (7.3; D-375) --------

// Two units on `transport`, each demoted at its first failure,
// lost_after_timeouts 2; unit 1 answers as `first` and unit 2 as `second`.
Rig& all_demoted(Rig& rig, Fault first, Fault second) {
    rig.bus.fault(1, first);
    rig.bus.fault(2, second);
    return rig;
}

CompiledChannel two_demoted_after_one(TransportKind transport) {
    CompiledChannel channel = channel_of(2, quick_failure(0, 1), transport);
    channel.connection.lost_after_timeouts = 2;
    return channel;
}

TEST(ChannelEngine, AnAllDemotedTcpChannelReconnectsByItsProbesTimeOuts) {
    // A gateway that accepts and never forwards: both units demoted, no
    // unit eligible, so each probe that times out adds to the run and every
    // second one loses the connection. The reconnects follow the back-off
    // (7.3: the first at once, then 1 s, doubling, as no valid answer came
    // since), and after each the units are DEMOTED again (7.4).
    Rig rig(two_demoted_after_one(TransportKind::TCP), 2);
    all_demoted(rig, Fault::SILENT, Fault::SILENT);
    rig.run_until(60 * SECOND);
    EXPECT_GE(rig.engine.counts().own_closes, 3U);
    const std::vector<std::int64_t>& connects = rig.transport.connect_times();
    ASSERT_GE(connects.size(), 4U);
    // Reconnects later than the first wait the growing back-off.
    EXPECT_GE(connects[2] - connects[1], SECOND);
    EXPECT_GE(connects[3] - connects[2], connects[2] - connects[1]);
    run_until_connected(rig, 0, 120 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
}

TEST(ChannelEngine, AnAllDemotedChannelAnsweredByGatewayExceptionsStays) {
    // 0x0A (UNREACHABLE) and 0x0B (TARGET_SILENT): the gateway answers
    // every probe, a valid frame that empties the run, so the connection
    // is never lost (7.3; D-375).
    for (const Fault fault : {Fault::UNREACHABLE, Fault::TARGET_SILENT}) {
        Rig rig(two_demoted_after_one(TransportKind::TCP), 2);
        all_demoted(rig, fault, fault);
        rig.run_until(60 * SECOND);
        EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
        EXPECT_EQ(rig.engine.counts().own_closes, 0U);
        EXPECT_EQ(rig.transport.connects(), 1);
    }
}

TEST(ChannelEngine, AGatewayExceptionBetweenProbeTimeOutsKeepsTheConnection) {
    // Unit 1 dead, unit 2 behind a gateway that cannot reach it, both
    // demoted: unit 2's probes are answered by an exception between unit
    // 1's probe time-outs, so the run never holds two (7.3; D-375).
    Rig rig(two_demoted_after_one(TransportKind::TCP), 2);
    all_demoted(rig, Fault::SILENT, Fault::UNREACHABLE);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
}

TEST(ChannelEngine, WithNoUnitEligibleAProbesDataAnswerEmptiesTheRun) {
    // D-375: both units demoted, unit 1 dead. Once unit 1's probes have
    // added to the run, unit 2 comes back: the exchange in which its probe
    // is answered with data leaves the run empty, before any poll of it
    // (lost_after_timeouts 10, so nothing is lost meanwhile).
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 1), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 10;
    Rig rig(std::move(channel), 2);
    all_demoted(rig, Fault::SILENT, Fault::SILENT);
    rig.run_until(5 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    ASSERT_GE(rig.engine.failures().timeout_run(), 1U);
    rig.bus.fault(2, Fault::NONE);
    // One exchange at a time, until unit 2's probe is answered.
    for (int index = 0; index < 10'000 && rig.state(1) == DeviceStatus::DEMOTED;
         ++index) {
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.engine.step()));
    }
    ASSERT_NE(rig.state(1), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.engine.failures().timeout_run(), 0U);
}

// The peer closes the connection now; steps until the engine has
// reconnected, up to `limit_ns`. The time from the close to the connect,
// or -1 if it did not reconnect.
std::int64_t peer_close_and_reconnect(Rig& rig, std::int64_t limit_ns) {
    const int connects = rig.transport.connects();
    rig.transport.close_by_peer();
    const std::int64_t closed_at = rig.clock.monotonic_ns();
    while (rig.transport.connects() == connects &&
           rig.clock.monotonic_ns() < limit_ns) {
        rig.run_until(rig.clock.monotonic_ns() + MILLISECOND);
    }
    return rig.transport.connects() == connects
               ? -1
               : rig.transport.connect_times().back() - closed_at;
}

// Steps `rig` a millisecond at a time until the bus has logged one more
// request, up to `limit_ns`; true when it did.
bool run_until_a_request(Rig& rig, std::int64_t limit_ns) {
    const std::size_t sent = rig.bus.log().size();
    while (rig.bus.log().size() == sent &&
           rig.clock.monotonic_ns() < limit_ns) {
        rig.run_until(rig.clock.monotonic_ns() + MILLISECOND);
    }
    return rig.bus.log().size() > sent;
}

TEST(ChannelEngine, WithNoUnitEligibleAnAnsweredProbeKeepsTheBackOffAtMin) {
    // D-375: every unit demoted behind a gateway that answers each probe
    // with an exception, and closes the session after each answered probe.
    // While no unit is eligible a probe's answer is the connection's valid
    // answer, so the reconnect back-off stays at `min` (1 s here) after
    // each session, instead of climbing to `max` (1, 2, 4, 8 s) although
    // every session answered.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 1), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 10;
    Rig rig(std::move(channel), 2);
    all_demoted(rig, Fault::UNREACHABLE, Fault::UNREACHABLE);
    rig.run_until(SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    constexpr std::int64_t LIMIT = 120 * SECOND;
    for (int session = 0; session < 4; ++session) {
        // A probe of this session answered, then the peer's close, which
        // waits the back-off (7.3): `min` each time.
        ASSERT_TRUE(run_until_a_request(rig, LIMIT));
        EXPECT_EQ(peer_close_and_reconnect(rig, LIMIT),
                  rig.channel.connection.reconnect_min_ns)
            << "session " << session;
    }
}

// Two units with the reconnect back-off grown to 4 s by two sessions that
// nothing answered: unit 2 silent and demoted at once; unit 1 silent and
// demoted at once too, or (`eligible`) still polled. Then unit 2 answers
// (busy), and the engine steps one exchange at a time until its probe is
// answered, and the peer closes at once: what the reconnect waited.
std::int64_t wait_after_an_answered_probe(bool eligible) {
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 1), TransportKind::TCP);
    // No close by the run of time-outs within the test: only the peer's.
    channel.connection.lost_after_timeouts = 1'000;
    if (eligible) {
        channel.devices[0].failure.demote_after = 100;
    }
    Rig rig(std::move(channel), 2);
    all_demoted(rig, Fault::SILENT, Fault::SILENT);
    constexpr std::int64_t LIMIT = 120 * SECOND;
    rig.run_until(500 * MILLISECOND);
    if (rig.state(1) != DeviceStatus::DEMOTED ||
        (rig.state(0) == DeviceStatus::DEMOTED) == eligible) {
        return -2;
    }
    // Two closes with no valid answer since the connect: 1 s, then 2 s.
    const std::int64_t first_wait = peer_close_and_reconnect(rig, LIMIT);
    const std::int64_t second_wait = peer_close_and_reconnect(rig, LIMIT);
    if (first_wait != SECOND || second_wait != 2 * SECOND) {
        return -3;
    }
    rig.bus.fault(2, Fault::BUSY);
    // Until the probe's answer has recovered unit 2 (not merely moved it).
    const auto recovered = [&rig] {
        return rig.state(1) == DeviceStatus::INITIALISING ||
               rig.state(1) == DeviceStatus::RUNNING;
    };
    const std::uint64_t losses = rig.engine.counts().losses;
    for (int index = 0; index < 100'000 && !recovered(); ++index) {
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.engine.step()));
    }
    if (!recovered() || rig.engine.counts().losses != losses) {
        return -4;
    }
    return peer_close_and_reconnect(rig, LIMIT);
}

TEST(ChannelEngine, WithNoUnitEligibleAProbesDataAnswerResetsTheBackOff) {
    // D-375: no unit eligible, so unit 2's answered probe is the
    // connection's valid answer: the back-off is `min` again (1 s), not the
    // 4 s it had grown to.
    EXPECT_EQ(wait_after_an_answered_probe(false), SECOND);
}

TEST(ChannelEngine, WithAUnitEligibleAProbesAnswerKeepsTheBackOff) {
    // R10 where it stands (D-375): unit 1 is still polled, so unit 2's
    // answered probe resets nothing: the reconnect waits the 4 s the
    // back-off had grown to.
    EXPECT_EQ(wait_after_an_answered_probe(true), 4 * SECOND);
}

TEST(ChannelEngine, AnAllDemotedRtuOverTcpChannelKeepsItsConnection) {
    // `rtu_over_tcp` has no run (7.3): probe time-outs close nothing.
    Rig rig(two_demoted_after_one(TransportKind::RTU_OVER_TCP), 2);
    all_demoted(rig, Fault::SILENT, Fault::SILENT);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
    EXPECT_EQ(rig.transport.connects(), 1);
}

TEST(ChannelEngine, EveryTimeOutLosesTheConnectionWithLostAfterOne) {
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 10), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 1;
    Rig rig(std::move(channel), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(SECOND);
    EXPECT_GT(rig.engine.counts().losses, 0U);
    EXPECT_TRUE(all_comm_failed(rig, 1));
}

TEST(ChannelEngine, AnOwnCloseNotBackWithinConnectTimeoutIsALoss) {
    // connect_timeout 500 ms, back-off from 1 s: a garbage frame closes the
    // connection twice; the second time no answer came since the connect,
    // so the reconnect waits 1 s, and at 500 ms the loss applies: COMM_FAIL
    // while the reconnect waits, though it then succeeds.
    CompiledChannel channel =
        channel_of(1, quick_failure(2, 10), TransportKind::TCP);
    channel.connection.connect_timeout_ns = 500 * MILLISECOND;
    Rig rig(std::move(channel), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.run_until(FAST_PERIOD + 100 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().resumed, 1U);  // the first: back at once
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    // The second close, at the next poll (400 ms), with no answer since the
    // connect: the reconnect waits 1 s, the loss applies after 500 ms.
    rig.run_until(2 * FAST_PERIOD + 499 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    rig.run_until(2 * FAST_PERIOD + 600 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().losses, 1U);
    EXPECT_TRUE(all_comm_failed(rig, 1));
}

// What reads answered with `fault` leave over two polls: the engine's and
// the device's counts, the device's state, its point's quality, and
// whether an ECHO_MISMATCH record was noted.
struct AfterRead {
    std::uint64_t broken = 0;
    std::uint64_t own_closes = 0;
    std::uint64_t resumed = 0;
    std::uint64_t losses = 0;
    std::uint64_t errors = 0;
    DeviceStatus state = DeviceStatus::CONNECTING;
    tag::Quality quality = tag::Quality::GOOD;
    bool echo_noted = false;
};

AfterRead after_reads_answered(Fault fault) {
    CompiledChannel channel =
        channel_of(1, quick_failure(2, 10), TransportKind::TCP);
    Rig rig(std::move(channel), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.bus.fault(1, fault);
    rig.run_until(2 * FAST_PERIOD + 100 * MILLISECOND);
    EventRecord record;
    return AfterRead{.broken = rig.engine.counts().broken,
                     .own_closes = rig.engine.counts().own_closes,
                     .resumed = rig.engine.counts().resumed,
                     .losses = rig.engine.counts().losses,
                     .errors = rig.engine.device_counts(0).errors,
                     .state = rig.state(0),
                     .quality = rig.tags.point(0, 0).quality,
                     .echo_noted = rig.engine.take_event(
                         0, DeviceEvent::ECHO_MISMATCH, record)};
}

TEST(ChannelEngine, AReadDecodedAsAnEchoMismatchIsABrokenAnswerWithNoRecord) {
    // 2.2 (DI 0.20, D-285; the C++ review of PR 396): ECHO_MISMATCH is a
    // write's; on a read it is a protocol's error, taken exactly as a
    // broken answer (the same closes, counts and state as a garbage frame)
    // and with no echo record.
    const AfterRead broken = after_reads_answered(Fault::GARBAGE);
    const AfterRead mismatch = after_reads_answered(Fault::ECHO_MISMATCH);
    EXPECT_GT(mismatch.broken, 0U);
    EXPECT_EQ(mismatch.broken, broken.broken);
    EXPECT_GT(mismatch.own_closes, 0U);
    EXPECT_EQ(mismatch.own_closes, broken.own_closes);
    EXPECT_EQ(mismatch.resumed, broken.resumed);
    EXPECT_EQ(mismatch.losses, broken.losses);
    EXPECT_EQ(mismatch.errors, broken.errors);
    EXPECT_EQ(mismatch.state, broken.state);
    EXPECT_EQ(mismatch.quality, broken.quality);
    EXPECT_FALSE(mismatch.echo_noted);
}

TEST(ChannelEngine, AReconnectKeepsADemotedDeviceDemoted) {
    // Q2: a demoted device is not polled again after a lost connection: no
    // burst of its retries after the reconnect.
    Rig rig(channel_of(2, quick_failure(2, 1), TransportKind::SERIAL), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.transport.close_by_peer();
    rig.run_until(3 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_LE(requests_of(rig.bus, 1), before + 1);  // a probe at most
}

// --- P2: a request that fails writes its points bad -----------------------

TEST(ChannelEngine, APartOfADeviceThatNeverAnswersGoesBad) {
    // A device of two blocks: registers 0 and 150, the second never
    // answered. The first stays GOOD; the second is BAD with COMM_FAIL
    // after its retries, though the device answers and is never demoted.
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0}, {.first = 150}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(1, 3);
    Rig rig(std::move(channel), 1);
    rig.bus.silent_from(1, 100);
    rig.run_until(SECOND);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 1, Flag::COMM_FAIL));
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
}

// --- P3: a stale frame does not start the second stage --------------------

TEST(ChannelEngine, ALateAnswerIsDroppedAndTheRetryWaitsItsOwnDeadline) {
    // TCP, time-out 100 ms, the unit answers after 150 ms: each attempt's
    // answer arrives during the next attempt as a stale frame and is
    // dropped; the attempt waits to its own first deadline and times out.
    // No broken frame, no close (`lost_after_timeouts` 10 keeps the run of
    // time-outs out of it).
    CompiledChannel channel =
        channel_of(1, quick_failure(2, 10), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 10;
    Rig rig(std::move(channel), 1);
    rig.transport.latency(1, 150 * MILLISECOND);
    rig.run_until(SECOND);
    EXPECT_GT(rig.engine.counts().stale_frames, 0U);
    EXPECT_EQ(rig.engine.counts().broken, 0U);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_GT(rig.engine.counts().timeouts, 0U);
}

TEST(ChannelEngine, AFrameWithAnotherTransactionIdIsDroppedAndTheAnswerTaken) {
    // A stray frame of another transaction arrives before the answer: it is
    // dropped, and the answer that follows is read GOOD.
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 7);
    rig.transport.latency(1, 5 * MILLISECOND);
    // tid 0x7FFF, unit 1, OK, 1 unit, value 99: no request has that id.
    rig.transport.inject(
        {std::byte{0x7F}, std::byte{0xFF}, std::byte{1}, std::byte{0},
         std::byte{0}, std::byte{1}, std::byte{0}, std::byte{99}},
        MILLISECOND);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.engine.counts().stale_frames, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 7);
}

// --- DI 0.26: the record of a stale frame ---------------------------------

// A frame of `unit` with transaction id 0x7FFF, which no request has: OK, 1
// unit, value 99.
std::vector<std::byte> stray_frame(std::uint8_t unit) {
    return {std::byte{0x7F}, std::byte{0xFF}, std::byte{unit}, std::byte{0},
            std::byte{0},    std::byte{1},    std::byte{0},    std::byte{99}};
}

TEST(ChannelEngine, AFrameOfAnEarlierTransactionIsNotedWithoutAReceivedUnit) {
    // 11.3 (DI 0.26, D-288): the frame carries d1's unit but another
    // transaction, as a TCP answer of an earlier request: STALE_FRAME of
    // d1, expected unit 1, no received unit.
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::TCP), 1);
    rig.transport.latency(1, 5 * MILLISECOND);
    rig.transport.inject(stray_frame(1), MILLISECOND);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EventRecord record;
    ASSERT_TRUE(rig.engine.take_event(0, DeviceEvent::STALE_FRAME, record));
    EXPECT_EQ(record.count, 1U);
    EXPECT_TRUE(record.has_details);
    EXPECT_EQ(record.expected_unit, 1U);
    EXPECT_FALSE(record.received_unit.has_value());
}

TEST(ChannelEngine, AFrameOfAnotherUnitIsNotedForTheDeviceWaitingWithItsUnit) {
    // 11.3 (DI 0.26, D-288): d1 is answered at 5 ms, then d2 is asked; a
    // frame of unit 3 arrives while d2 waits. The record is d2's, with
    // the unit it waited for (2) and the one received (3); d1 has none.
    Rig rig(channel_of(2, quick_failure(2, 10), TransportKind::RTU_OVER_TCP),
            2);
    rig.transport.latency(1, 5 * MILLISECOND);
    rig.transport.latency(2, 5 * MILLISECOND);
    constexpr std::uint8_t STRANGER = 3;
    rig.transport.inject(stray_frame(STRANGER), 7 * MILLISECOND);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.engine.counts().stale_frames, 1U);
    EventRecord record;
    EXPECT_FALSE(rig.engine.take_event(0, DeviceEvent::STALE_FRAME, record));
    ASSERT_TRUE(rig.engine.take_event(1, DeviceEvent::STALE_FRAME, record));
    EXPECT_EQ(record.count, 1U);
    EXPECT_EQ(record.expected_unit, 2U);
    EXPECT_EQ(record.received_unit, std::optional<std::uint32_t>{STRANGER});
}

// --- P6: the silence of a serial line -------------------------------------

TEST(ChannelEngine, ASerialLineKeepsThreeAndAHalfCharactersAfterAGoodAnswer) {
    // 9,600 bit/s 8E1: 3.5 characters are 4.01 ms; with `turnaround` 2 ms
    // the next request waits 6.01 ms after the last byte of the answer.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line = LineTiming{.bit_rate = 9600,
                              .bits_per_char = bits_per_char(8, true, 1),
                              .turnaround_ns = 2 * MILLISECOND};
    Rig rig(std::move(channel), 2);
    rig.run_until(50 * MILLISECOND);
    const std::vector<std::int64_t> first = times_of(rig.bus, 1);
    const std::vector<std::int64_t> second = times_of(rig.bus, 2);
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());
    const std::int64_t gap = inter_frame_gap_ns(rig.channel.line);
    EXPECT_EQ(gap, 4'010'417 + 2 * MILLISECOND);
    EXPECT_GE(second.front() - (first.front() + LATENCY), gap);
}

TEST(ChannelEngine, BytesDuringTheQuietTimeAreNotTheNextAnswer) {
    // A time-out of unit 1, then noise arrives during the quiet time: it is
    // discarded before the next request, whose answer is read GOOD.
    Rig rig(channel_of(2, quick_failure(0, 5), TransportKind::SERIAL), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.bus.set(2, 0, 0, 5);
    rig.transport.inject({std::byte{0x55}, std::byte{0x55}, std::byte{0x55}},
                         110 * MILLISECOND);
    rig.run_until(200 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().broken, 0U);
    EXPECT_EQ(rig.tags.point(1, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(1, 0).value, 5);
}

TEST(ChannelEngine, APartialSendOnASerialLineIsATimeOut) {
    // Q7: not a close; the request is tried again.
    Rig rig(channel_of(1, quick_failure(2, 5), TransportKind::SERIAL), 1);
    rig.transport.partial_sends(1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(rig.engine.counts().retries, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, ASendThatTakesNothingOnASerialLineReopensThePort) {
    // D-288 (#106, r-3d): a line that takes no byte of a frame is held
    // off, unlike a frame taken in part (a time-out, above): the port is
    // lost, every device COMM_FAIL, and opened again, whose flush drops
    // what the line held.
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::SERIAL), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.failed_sends(1);
    rig.run_until(FAST_PERIOD + MILLISECOND);
    EXPECT_EQ(rig.engine.counts().losses, 1U);
    EXPECT_EQ(rig.engine.counts().retries, 0U);
    EXPECT_TRUE(all_comm_failed(rig, 1));
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.transport.connect_times().size(), 2U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

// --- Q1: a retry takes its turn -------------------------------------------

TEST(ChannelEngine, ARetryWaitsForTheOtherDevicesDueAtTheSameTime) {
    // Dead unit 1 (retries 2) and live unit 2 in one group: unit 2 is read
    // between unit 1's first attempt and its retry, which is due when the
    // failure is seen, after unit 2's poll (Q1).
    Rig rig(channel_of(2, quick_failure(2, 5), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(2 * FAST_PERIOD);
    const std::vector<std::int64_t> dead = times_of(rig.bus, 1);
    const std::vector<std::int64_t> live = times_of(rig.bus, 2);
    ASSERT_GE(dead.size(), 2U);
    ASSERT_FALSE(live.empty());
    EXPECT_LT(live.front(), dead[1]);
}

// --- Q4: the probe budget, measured ---------------------------------------

// The share of line time the probes of `dead` units took from `from_ns` to
// `to_ns`, each probe holding the line for its time-out.
double probe_share(const SimBus& bus, std::uint8_t dead, std::int64_t from_ns,
                   std::int64_t to_ns, std::int64_t timeout_ns) {
    std::int64_t busy = 0;
    for (const LoggedRequest& request : bus.log()) {
        if (request.unit_id >= 2 && request.unit_id <= dead + 1 &&
            request.time_ns >= from_ns && request.time_ns < to_ns) {
            busy += timeout_ns;
        }
    }
    return static_cast<double>(busy) / static_cast<double>(to_ns - from_ns);
}

TEST(ChannelEngine, TheProbeBudgetKeepsTheLivePeriod) {
    // One live unit in a 1 s group and 20 dead ones behind a serial line,
    // time-out 100 ms, back-off 1 s to 4 s. A probe goes only when no poll
    // falls due within its time-out, unless it waited 10 time-outs: the
    // live unit's period stays within one probe of 1 s (measured: 1.003 s),
    // and the probes, which use the idle time only, take 49 % of the line
    // here (D-138).
    CompiledChannel channel =
        channel_of(21, quick_failure(0, 1), TransportKind::SERIAL, 1);
    Rig rig(std::move(channel), 21);
    for (std::uint8_t unit = 2; unit <= 21; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    rig.run_until(310 * SECOND);
    const std::int64_t worst =
        longest_gap_after(times_of(rig.bus, 1), 10 * SECOND);
    const double share =
        probe_share(rig.bus, 20, 10 * SECOND, 310 * SECOND, 100 * MILLISECOND);
    EXPECT_LE(worst, SECOND + 100 * MILLISECOND + 25 * MILLISECOND);
    EXPECT_LE(share, 0.60);
}

// --- C++ review: R8, P3, Q11 to Q15 ---------------------------------------

// A one-device channel whose only reads are a chain (a value at 0 and its
// companion at 100, 4 units per request) and no range: no probe request
// (K1), but a poll cycle that reads no side effect, so it is probed by that
// cycle (R8; D-366).
CompiledChannel chain_only(TransportKind transport) {
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}}},
        ReadRules{.max_units = 4});
    channel.transport = transport;
    channel.devices[0].failure = quick_failure(0, 1);
    quality_from_companions(channel, 0, 0);
    return channel;
}

TEST(ChannelEngine, ADeviceWithoutAProbeRequestIsProbedByAWholePollCycle) {
    // R8: its only requests are a chain, so no probe request exists. It is
    // demoted, probed by one poll cycle per back-off (the cycle's first
    // request each time, the probe), and recovers when the unit answers.
    Rig rig(chain_only(TransportKind::SERIAL), 1);
    ASSERT_FALSE(rig.channel.devices[0].plan.probe.has_value());
    ASSERT_TRUE(probeable(rig.channel.devices[0].plan));
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.run_until(8 * SECOND);
    // Probes at about 1, 3 and 7 s after the demotion: one read each.
    EXPECT_EQ(requests_of(rig.bus, 1), before + 3);
    rig.bus.fault(1, Fault::NONE);
    rig.bus.set(1, 0, 0, 3);
    rig.run_until(13 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 3);
}

TEST(ChannelEngine, AFullPeriodOfRefusalsIsRefusingProbedAndRecovered) {
    // DI 3.5, 7.4 (0.19, the owner's ruling on #364, D-278): every read of
    // a full poll period (the slow group's 10 s) refuses service: REFUSING,
    // its point BAD (STALE, D-131) without COMM_FAIL, no more polls, a probe
    // every back-off. A probe answered with values recovers it through
    // INITIALISING to RUNNING.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 4);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    rig.bus.fault(1, Fault::REFUSES_SERVICE);
    rig.run_until(11 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::REFUSING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::NOT_INIT));
    const std::size_t before = requests_of(rig.bus, 1);
    rig.run_until(15 * SECOND);
    // Probes only, at 1, 2 and 4 s of back-off: three at most in 4 s,
    // against twenty polls of the fast group.
    EXPECT_LE(requests_of(rig.bus, 1), before + 3);
    EXPECT_GE(requests_of(rig.bus, 1), before + 1);
    EXPECT_EQ(rig.state(0), DeviceStatus::REFUSING);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(25 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 4);
}

TEST(ChannelEngine, AnUnmarkedDeviceInvalidNeverMakesTheDeviceRefusing) {
    // Only a refusal of service counts (2.2, D-278): a whole-answer
    // DEVICE_INVALID without the mark, for six full periods, leaves the
    // device RUNNING, its point BAD.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::DEVICE_INVALID);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
}

TEST(ChannelEngine,
     ADemotedDeviceWhoseProbeIsRefusedIsInitialisingThenRefusing) {
    // The owner's ruling on #364: a refusal is an answer, so the probe
    // recovers the demoted device to INITIALISING, not to REFUSING; a full
    // period of refusals after that makes it REFUSING.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.bus.fault(1, Fault::REFUSES_SERVICE);
    std::int64_t when = 500 * MILLISECOND;
    while (rig.state(0) == DeviceStatus::DEMOTED && when < 5 * SECOND) {
        when += 10 * MILLISECOND;
        rig.run_until(when);
    }
    EXPECT_NE(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_NE(rig.state(0), DeviceStatus::REFUSING);
    rig.run_until(when + 11 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::REFUSING);
}

TEST(ChannelEngine, AProbeCycleAnsweredAbsentWritesItsPointsAbsent) {
    // The review of PR 366: a whole poll cycle read as a probe (R8) and
    // answered ABSENT writes its points ABSENT, as a poll's answer does,
    // whatever the protocol left in the sink.
    Rig rig(chain_only(TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.bus.fault(1, Fault::ABSENT);
    std::int64_t when = 500 * MILLISECOND;
    while (rig.state(0) == DeviceStatus::DEMOTED && when < 5 * SECOND) {
        when += MILLISECOND;
        rig.run_until(when);
    }
    ASSERT_NE(rig.state(0), DeviceStatus::DEMOTED);
    // The chain is published whole at its last part, which follows the
    // probe in the same cycle, before the group's next period.
    rig.run_until(when + 50 * MILLISECOND);
    EXPECT_EQ(rig.engine.points_absent(0), 2U);
}

// --- D-366: a device no request can probe without a side effect ----------

// Unit 1 reads only a `kind` range at 0 (`side_effect` or `exclusive`), so
// neither a probe request nor a poll cycle can probe it without a side
// effect; with `live`, unit 2 reads a plain point.
CompiledChannel unprobeable(TransportKind transport, ReadRange::Kind kind,
                            bool live) {
    ReadRules rules{.max_units = LARGE};
    rules.ranges = {
        ReadRange{.kind = kind, .unit_id = 1, .first = 0, .last = 0}};
    std::vector<DeviceSpec> devices{
        {.name = "d1", .unit_id = 1, .points = adjacent(0, 1)}};
    if (live) {
        devices.push_back(
            {.name = "d2", .unit_id = 2, .points = adjacent(0, 1)});
    }
    CompiledChannel channel = make_channel(devices, rules);
    channel.transport = transport;
    for (CompiledDevice& device : channel.devices) {
        device.failure = quick_failure(0, 1);
    }
    return channel;
}

// #136 c8.1: a probe never reads a side-effect or exclusive range. A unit
// that reads only a `kind` range, demoted, is sent nothing more for 2,000 s,
// though it answers again, and stays DEMOTED with its point BAD and
// COMM_FAIL.
// The plan of a unit that reads only a side-effect or exclusive range: no
// probe request, and nothing else probes it (`probeable`).
void expect_unprobeable(const ReadPlan& plan) {
    ASSERT_FALSE(plan.probe.has_value());
    ASSERT_FALSE(probeable(plan));
}

// Nothing was sent to unit 1 since `before`, and its device is still DEMOTED
// with its point BAD and COMM_FAIL.
void expect_still_demoted(Rig& rig, std::size_t before) {
    EXPECT_EQ(requests_of(rig.bus, 1), before);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

void expect_never_probed(ReadRange::Kind kind) {
    Rig rig(unprobeable(TransportKind::SERIAL, kind, false), 1);
    expect_unprobeable(rig.channel.devices[0].plan);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(2000 * SECOND);
    expect_still_demoted(rig, before);
}

TEST(ChannelEngine, ADeviceThatReadsOnlyASideEffectIsNeverProbed) {
    expect_never_probed(ReadRange::Kind::SIDE_EFFECT);
    expect_never_probed(ReadRange::Kind::EXCLUSIVE);
}

TEST(ChannelEngine, AReconnectPollsADeviceThatIsNotProbeableAgain) {
    // D-366: after a peer close and a reconnect the demoted unit is polled
    // again, its side-effect range read by its poll, and RUNNING when it
    // answers.
    Rig rig(unprobeable(TransportKind::TCP, ReadRange::Kind::SIDE_EFFECT, true),
            2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    ASSERT_EQ(rig.state(1), DeviceStatus::RUNNING);
    rig.bus.fault(1, Fault::NONE);
    rig.bus.set(1, 0, 0, 5);
    rig.run_until(20 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.transport.close_by_peer();
    rig.run_until(40 * SECOND);
    EXPECT_GE(rig.engine.counts().losses, 1U);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 5);
}

TEST(ChannelEngine, AnOwnCloseResumedKeepsADeviceThatIsNotProbeableDemoted) {
    // D-366, R-17: a close the driver made itself and resumed within
    // `connect_timeout` is no reconnect: the unit stays DEMOTED and is sent
    // nothing.
    Rig rig(unprobeable(TransportKind::TCP, ReadRange::Kind::SIDE_EFFECT, true),
            2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.bus.fault(1, Fault::NONE);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.transport.partial_sends(1);
    rig.run_until(20 * SECOND);
    EXPECT_GE(rig.engine.counts().own_closes, 1U);
    EXPECT_EQ(rig.engine.counts().resumed, rig.engine.counts().own_closes);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(requests_of(rig.bus, 1), before);
}

TEST(ChannelEngine, BytesThatStartNoAnswerEndTheSecondStage) {
    // A serial unit sends three bytes 5 ms after the request and nothing
    // more: the answer is broken 20 ms (the margin) after its first byte,
    // not at the 100 ms time-out.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.transport.inject({std::byte{0}, std::byte{0}, std::byte{1}},
                         5 * MILLISECOND);
    rig.run_until(30 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().broken, 1U);
    EXPECT_EQ(rig.engine.counts().timeouts, 0U);
}

TEST(ChannelEngine, AStaleFrameNeverMakesTheWaitLonger) {
    // P3, the other direction: 1,200 bit/s, time-out 100 ms, the unit
    // answers only after 500 ms, and a stale frame arrives at 90 ms. The
    // attempt still times out at its first deadline (173 ms); the late
    // answer is not taken.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line = LineTiming{.bit_rate = 1200,
                              .bits_per_char = bits_per_char(8, true, 1)};
    Rig rig(std::move(channel), 1);
    rig.transport.latency(1, 500 * MILLISECOND);
    rig.transport.inject(
        {std::byte{0x7F}, std::byte{0xFF}, std::byte{1}, std::byte{0},
         std::byte{0}, std::byte{1}, std::byte{0}, std::byte{9}},
        90 * MILLISECOND);
    rig.run_until(190 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().stale_frames, 1U);
    EXPECT_EQ(rig.engine.counts().timeouts, 1U);
    EXPECT_NE(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, ASecondOwnCloseBeforeAnyAnswerWaitsTheBackOff) {
    // 7.3: the second close comes before any valid answer: the reconnect
    // waits `reconnect.min` (1 s), not at once.
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.run_until(2 * FAST_PERIOD + 10 * MILLISECOND);
    const std::vector<std::int64_t>& connects = rig.transport.connect_times();
    ASSERT_EQ(connects.size(), 2U);  // the first close reconnected at once
    rig.run_until(4 * SECOND);
    ASSERT_GE(connects.size(), 3U);
    EXPECT_GE(connects[2] - connects[1], SECOND);
}

TEST(ChannelEngine, ASendThatFailsWithNothingSentLosesTheConnection) {
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.failed_sends(1);
    rig.run_until(FAST_PERIOD + MILLISECOND);
    EXPECT_EQ(rig.engine.counts().losses, 1U);
    EXPECT_TRUE(all_comm_failed(rig, 1));
}

TEST(ChannelEngine, AProbeWaitsAtMostOneSecond) {
    // A device time-out of 3 s; its probe waits 1 s (7.4): the second
    // probe follows the first by 1 s plus the doubled back-off (2 s).
    FailureRules rules = quick_failure(0, 1);
    rules.timeout_ns = 3 * SECOND;
    CompiledChannel channel = channel_of(1, rules, TransportKind::TCP);
    channel.connection.lost_after_timeouts = 10;
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(20 * SECOND);
    const std::vector<std::int64_t> sent = times_of(rig.bus, 1);
    ASSERT_GE(sent.size(), 3U);  // the poll, then two probes
    EXPECT_EQ(sent[2] - sent[1], SECOND + 2 * SECOND);
}

TEST(ChannelEngine, AChainIsPublishedWholeAndItsDependentsFollowAFailure) {
    // A value at 0 with its companion at 100 (4 units per request): nothing
    // is written after the first request, both after the second. When the
    // companion's request fails, the companion goes BAD with COMM_FAIL and
    // the value goes BAD with it, through its companion's outcome (DI 5.5,
    // conformance test 8; review G1), and stays BAD.
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}}},
        ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 10);
    quality_from_companions(channel, 0, 0);
    Rig rig(std::move(channel), 1);
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).writes, 1);
    EXPECT_EQ(rig.tags.point(0, 1).writes, 1);
    // Both written when the second answer was in, not the value first.
    EXPECT_EQ(rig.tags.point(0, 0).time_ns, rig.tags.point(0, 1).time_ns);
    // The companion written before its dependent (P8's order).
    ASSERT_GE(rig.tags.order().size(), 2U);
    EXPECT_EQ(rig.tags.order()[0].second, 1U);
    rig.bus.silent_from(1, 100);
    rig.run_until(FAST_PERIOD + 200 * MILLISECOND);
    EXPECT_TRUE(rig.tags.has_flag(0, 1, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    // The companion still before its dependent.
    EXPECT_EQ(rig.tags.order().back().second, 0U);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);
}

TEST(ChannelEngine, AFailedMiddlePartIsWrittenBeforeItsChainEnds) {
    // M2, J2: chain 0 <- 20 <- 40 on a device paced at one request every
    // 2 s, so the chain's last part goes 2 s after its middle one. The middle
    // part (at 20) is unanswered from 1 s (time-out 100 ms, no retry): its
    // point is COMM_FAIL at its own failure, not at the chain's end.
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .companions = {1}},
                                  {.first = 20, .companions = {2}},
                                  {.first = 40}},
                       .pacing = {.min_request_interval_ns = 2 * SECOND}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 100);
    Rig rig(std::move(channel), 1);
    rig.run_until(SECOND);
    rig.bus.silent_from(1, 20, 20);
    std::int64_t middle = 0;
    for (std::int64_t now = rig.clock.monotonic_ns(); now <= 40 * SECOND;
         now += 10 * MILLISECOND) {
        rig.run_until(now);
        if (rig.tags.has_flag(0, 1, Flag::COMM_FAIL)) {
            middle = now;
            break;
        }
    }
    ASSERT_GT(middle, 0);
    std::int64_t sent = 0;
    for (const LoggedRequest& request : rig.bus.log()) {
        if (request.first == 20 && request.time_ns >= SECOND) {
            sent = request.time_ns;
            break;
        }
    }
    ASSERT_GT(sent, 0);
    // One time-out and the sampling; the chain's end is 2 s later.
    EXPECT_LE(middle - sent, 100 * MILLISECOND + 20 * MILLISECOND);
}

TEST(ChannelEngine, AChainWhoseMiddlePartFailsWritesAllItsPoints) {
    // A value at 0 with companions at 100 and 150, one request each. The
    // request at 100 times out: when the chain's last request is in, the
    // companion at 100 is BAD with COMM_FAIL, the one at 150 GOOD, and the
    // value BAD through its failed companion, all at once (G1, P9).
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .companions = {1, 2}},
                                  {.first = 100},
                                  {.first = 150}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 10);
    quality_from_companions(channel, 0, 0);
    Rig rig(std::move(channel), 1);
    rig.bus.silent_from(1, 100, 100);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.bus.log().size(), 3U);  // the chain read to its end
    EXPECT_TRUE(rig.tags.has_flag(0, 1, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 2).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_EQ(rig.tags.point(0, 0).writes, 1);
    EXPECT_EQ(rig.tags.point(0, 0).time_ns, rig.tags.point(0, 2).time_ns);
    EXPECT_EQ(rig.tags.point(0, 1).time_ns, rig.tags.point(0, 2).time_ns);
}

TEST(ChannelEngine, AChainWithABusyPartPublishesNothing) {
    // P9: as above, the request at 100 answered busy: nothing of the chain
    // is written, and busy writes nothing either.
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .companions = {1, 2}},
                                  {.first = 100},
                                  {.first = 150}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 10);
    Rig rig(std::move(channel), 1);
    rig.bus.busy_at(1, 100);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.bus.log().size(), 3U);
    EXPECT_EQ(rig.tags.point(0, 0).writes, 0);
    EXPECT_EQ(rig.tags.point(0, 1).writes, 0);
    EXPECT_EQ(rig.tags.point(0, 2).writes, 0);
}

TEST(ChannelEngine, ADeviceDemotedTwiceIsWrittenCommFailTwice) {
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(4 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

TEST(ChannelEngine, AnAbsentAnswerWritesThePointsAbsentNotCommFail) {
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::ABSENT);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);  // an answer
    EXPECT_EQ(rig.tags.point(0, 0).writes, 1);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_NE(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, AWholeAnswerDeviceInvalidWritesEveryPointBadNotCommFail) {
    // 2.2, 5.2 row 4, annex A (#364, D-278): a read answered as a whole
    // that the device cannot serve its values (Modbus exception 04) writes
    // each point of the request DEVICE_INVALID, BAD without COMM_FAIL, and
    // counts it in `invalid`; it never demotes. Before the fix nothing was
    // written and the point kept its GOOD value.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 4);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    const int writes = rig.tags.point(0, 0).writes;
    rig.bus.fault(1, Fault::DEVICE_INVALID);
    rig.run_until(3 * FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);  // an answer
    EXPECT_GT(rig.tags.point(0, 0).writes, writes);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_GT(rig.engine.device_counts(0).invalid, 0U);
}

// The slots of `device` that `engine` holds answers in, taking them; each
// slot's code and count into `taken` (D-306).
std::vector<std::pair<std::size_t, ExceptionCount>> taken_codes(
    ChannelEngine& engine, std::uint32_t device) {
    std::vector<std::pair<std::size_t, ExceptionCount>> taken;
    ExceptionCount counted;
    for (std::size_t slot = 0; slot <= EXCEPTION_SLOTS; ++slot) {
        if (engine.take_exceptions(device, slot, counted)) {
            taken.emplace_back(slot, counted);
        }
    }
    return taken;
}

TEST(ChannelEngine, EachAnswerWithAProtocolCodeIsCountedInItsSlot) {
    // 11.3 (DI 0.28, D-306): every answer whose decode carries a protocol
    // code is counted in that code's slot, whatever it decoded to (here
    // BUSY, 06, which the tags count as a refusal); a take forgets them,
    // and answers without a code count nothing.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 4);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_TRUE(taken_codes(rig.engine, 0).empty());
    rig.bus.fault(1, Fault::BUSY);
    rig.run_until(3 * FAST_PERIOD - MILLISECOND);
    const std::uint64_t busy = rig.engine.device_counts(0).refusals;
    ASSERT_GT(busy, 0U);
    using Taken = std::vector<std::pair<std::size_t, ExceptionCount>>;
    EXPECT_EQ(taken_codes(rig.engine, 0),
              (Taken{{BUSY_CODE, {.code = BUSY_CODE, .count = busy}}}));
    EXPECT_TRUE(taken_codes(rig.engine, 0).empty());  // taken
    // Another code, another slot; another device, none.
    rig.bus.fault(1, Fault::UNREACHABLE);
    rig.run_until(5 * FAST_PERIOD - MILLISECOND);
    const Taken unreachable = taken_codes(rig.engine, 0);
    ASSERT_EQ(unreachable.size(), 1U);
    EXPECT_EQ(unreachable.front().first, UNREACHABLE_CODE);
    EXPECT_EQ(unreachable.front().second.code, UNREACHABLE_CODE);
    EXPECT_TRUE(taken_codes(rig.engine, 1).empty());
}

TEST(ChannelEngine, OnRtuOverTcpAReadTimeOutNeverClosesTheConnection) {
    // 7.3: no close for read time-outs, the quiet time after each, and the
    // device demoted by its count.
    Rig rig(channel_of(1, quick_failure(0, 3), TransportKind::RTU_OVER_TCP), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::vector<std::int64_t> sent = times_of(rig.bus, 1);
    ASSERT_GE(sent.size(), 2U);
    EXPECT_GE(sent[1] - sent[0], 100 * MILLISECOND + MIN_MARGIN_NS);
}

// D-372: an answer a gateway forwards in pieces 30 ms apart, well over the
// 20 ms margin, and inside the 100 ms time-out: 8 bytes in pieces of 3.
constexpr std::size_t CHUNK_BYTES = 3;
constexpr std::int64_t CHUNK_GAP = 30 * MILLISECOND;

// The first read of unit 1 on `transport`, answered in pieces; the run
// ends before the next poll.
Rig& read_in_pieces(Rig& rig) {
    rig.bus.set(1, 0, 0, 7);
    rig.transport.chunked(1, CHUNK_BYTES, CHUNK_GAP);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    return rig;
}

TEST(ChannelEngine, OnRtuOverTcpAReadForwardedInPiecesIsAnswered) {
    // 7.1, D-372: the rest of the answer has the request's time-out, not
    // the 20 ms margin: the read is GOOD, and nothing is closed.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::RTU_OVER_TCP), 1);
    read_in_pieces(rig);
    EXPECT_EQ(rig.tags.point(0, 0).value, 7);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.engine.counts().broken, 0U);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
}

TEST(ChannelEngine, OnRtuOverTcpALatePieceStillHasTheTimeOutAfterIt) {
    // D-372: the bound of an answer begun at the last instant of its first
    // stage moves with it. The first piece 90 ms after the send, the last
    // 60 ms later: 150 ms, past the 120 ms of a margin-only bound, within
    // the 200 ms of the time-out twice.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::RTU_OVER_TCP), 1);
    rig.transport.latency(1, 90 * MILLISECOND);
    read_in_pieces(rig);
    EXPECT_EQ(rig.tags.point(0, 0).value, 7);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.engine.counts().broken, 0U);
}

TEST(ChannelEngine, OnTcpAReadForwardedInPiecesIsBroken) {
    // 7.1: `tcp` keeps the margin. The same answer is broken after its
    // first piece; the connection is closed (7.3) and the point COMM_FAIL.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    read_in_pieces(rig);
    EXPECT_EQ(rig.engine.counts().broken, 1U);
    EXPECT_GE(rig.engine.counts().own_closes, 1U);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

TEST(ChannelEngine, ARefusedEncodeEndsTheRequestAndTheEngineMovesOn) {
    // Q11: a request the protocol cannot encode (more units than the test
    // protocol reads) fails without I/O; the clock moves on.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 5), TransportKind::TCP);
    channel.devices[0].plan.requests[0].count = 1000;
    Rig rig(std::move(channel), 1);
    const std::size_t steps = run_engine(rig.engine, rig.clock, SECOND);
    EXPECT_LT(steps, 100U);
    EXPECT_EQ(rig.engine.counts().requests, 0U);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

TEST(ChannelEngine, OnAStreamBytesAfterAFrameStartTheNextOne) {
    // Q12: a stale frame and the start of the answer arrive in one read on
    // a stream; the stale one is dropped and the rest read as the answer.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 4);
    rig.transport.latency(1, 2 * MILLISECOND);
    rig.transport.inject(
        {std::byte{0x7F}, std::byte{0xFF}, std::byte{1}, std::byte{0},
         std::byte{0}, std::byte{1}, std::byte{0}, std::byte{9}},
        2 * MILLISECOND);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.engine.counts().stale_frames, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 4);
}

TEST(ChannelEngine, KeysOutOfRangeAreRefusedWhenTheEngineIsBuilt) {
    // Q13: a back-off of 0 would spin.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 5), TransportKind::TCP);
    channel.connection.reconnect_min_ns = 0;
    Rig rig(std::move(channel), 1);
    EXPECT_FALSE(rig.engine.status().ok());
    EXPECT_EQ(rig.engine.step(), ChannelEngine::NEVER);
    EXPECT_EQ(rig.transport.connects(), 0);
}

TEST(ChannelEngine, WithNoUnitEligibleAProbeAnswerEmptiesTheRun) {
    // D-375, which supersedes R10 in part: the only unit is demoted, so no
    // unit is eligible and a probe's time-out would add to the run; its
    // answer empties it.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.engine.failures().timeout_run(), 1U);
    rig.bus.fault(1, Fault::BUSY);  // the probe will be answered
    // The probe falls due 1 s after the demotion at 100 ms; stop right
    // after its exchange, before the recovered device's own poll.
    rig.run_until(1100 * MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::INITIALISING);
    EXPECT_EQ(rig.engine.failures().timeout_run(), 0U);
}

// The run before and after the exchange of unit 1's probe, answered as
// `answer`, with unit 2 polled and silent building the run (lost after 10)
// and unit 1 demoted at its first failure. Empty on a setup that failed.
std::optional<std::pair<std::uint32_t, std::uint32_t>> run_around_a_probe(
    Fault answer) {
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 100), TransportKind::TCP);
    channel.devices[0].failure.demote_after = 1;
    channel.connection.lost_after_timeouts = 10;
    Rig rig(std::move(channel), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    if (rig.state(0) != DeviceStatus::DEMOTED ||
        rig.state(1) == DeviceStatus::DEMOTED) {
        return std::nullopt;
    }
    rig.bus.fault(1, answer);
    // One exchange at a time, until unit 1's probe has gone out.
    const std::size_t sent = requests_of(rig.bus, 1);
    std::uint32_t before = 0;
    for (int index = 0; index < 10'000 && requests_of(rig.bus, 1) == sent;
         ++index) {
        before = rig.engine.failures().timeout_run();
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.engine.step()));
    }
    if (requests_of(rig.bus, 1) == sent) {
        return std::nullopt;
    }
    return std::pair{before, rig.engine.failures().timeout_run()};
}

TEST(ChannelEngine, WithAUnitEligibleAProbeAnswerLeavesTheRun) {
    // R10, where it stands (D-375): unit 2 is polled and silent, so its
    // read time-outs build the run; unit 1 is demoted, then its probe is
    // answered, with data (busy) or by a gateway's exception. That
    // exchange leaves the run as it was.
    for (const Fault answer : {Fault::BUSY, Fault::UNREACHABLE}) {
        const auto run = run_around_a_probe(answer);
        ASSERT_TRUE(run.has_value());
        // A setup that failed gives (0, 1), which fails both checks below.
        const auto [before, after] =
            run.value_or(std::pair<std::uint32_t, std::uint32_t>{0, 1});
        EXPECT_GE(before, 1U);
        EXPECT_EQ(after, before);
    }
}

// --- Tests the mutation pass of Q15 asked for -----------------------------

TEST(ChannelEngine, AStepWhileIdleLearnsOfThePeersClose) {
    // 7.3 "Idle close": a slow group, the peer closes while the engine waits;
    // the next boundary finds it without sending anything.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP, SLOW), 1);
    rig.run_until(SECOND);
    const std::uint64_t requests = rig.engine.counts().requests;
    rig.transport.close_by_peer();
    (void)rig.engine.step();
    EXPECT_EQ(rig.engine.counts().losses, 1U);
    EXPECT_EQ(rig.engine.counts().requests, requests);
}

TEST(ChannelEngine, AConnectThatSucceedsAfterTheWindowIsStillALoss) {
    // R-17, P1: connect_timeout 500 ms, each connect taking 300 ms. Connected
    // at 300 ms, a broken answer at 301 ms closes the connection; with no
    // answer since the connect the reconnect waits 400 ms and starts at
    // 701 ms, inside the window, and succeeds at 1001 ms, after it: the
    // rules of a lost connection apply then.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 10), TransportKind::TCP);
    channel.connection.connect_timeout_ns = 500 * MILLISECOND;
    channel.connection.reconnect_min_ns = 400 * MILLISECOND;
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.transport.connect_delay(300 * MILLISECOND);
    rig.run_until(1001 * MILLISECOND + MILLISECOND / 2);
    EXPECT_EQ(rig.transport.connect_times(),
              (std::vector<std::int64_t>{0, 701 * MILLISECOND}));
    EXPECT_EQ(rig.engine.counts().losses, 1U);
    EXPECT_EQ(rig.engine.counts().resumed, 0U);
    EXPECT_TRUE(all_comm_failed(rig, 1));
}

TEST(ChannelEngine, OneProbeServesTwoSlicesOfOneUnit) {
    // Q5: two devices on one dead unit, demoted together: one probe per
    // back-off, not two.
    CompiledChannel channel =
        make_channel({{.name = "a", .unit_id = 1, .points = adjacent(0, 1)},
                      {.name = "b", .unit_id = 1, .points = adjacent(10, 1)}},
                     ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::SERIAL;
    for (CompiledDevice& device : channel.devices) {
        device.failure = quick_failure(0, 1);
    }
    // The first device, which probes for the unit, waits 4 s; the second
    // would probe after 1 s.
    channel.devices[0].failure.backoff_ns = 4 * SECOND;
    channel.devices[0].failure.backoff_max_ns = 8 * SECOND;
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.run_until(4 * SECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), before);  // no probe of its own
    rig.run_until(4300 * MILLISECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), before + 1);  // one, for both
}

TEST(ChannelEngine, CommFailIsWrittenOnceNotAtEveryRefusedConnect) {
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.transport.refuse_connects(3, MILLISECOND);
    // Refused at 0, 1, 3 and connected at 7 s: one COMM_FAIL write until
    // then.
    rig.run_until(7 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::CONNECTING);
    EXPECT_EQ(rig.tags.point(0, 0).writes, 1);
}

TEST(ChannelEngine, AFrameThatCameWithThePreviousAnswerIsReadNext) {
    // Q12: on a stream the bytes after a frame are kept: the next request's
    // whole answer came in the same read as the previous one (transaction
    // id 1, value 77), and is taken without waiting.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.bus.set(1, 0, 0, 5);
    rig.transport.trailing({std::byte{0}, std::byte{1}, std::byte{1},
                            std::byte{0}, std::byte{0}, std::byte{1},
                            std::byte{0}, std::byte{77}});
    rig.run_until(FAST_PERIOD + MILLISECOND / 2);
    EXPECT_EQ(rig.tags.point(0, 0).value, 77);
}

TEST(ChannelEngine, AnEarlyStaleFrameDoesNotShortenTheWait) {
    // P3: a stale frame at 10 ms, the answer at 50 ms, time-out 100 ms:
    // after the stale frame the first deadline holds, so the answer is
    // taken.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::SERIAL), 1);
    rig.bus.set(1, 0, 0, 6);
    rig.transport.latency(1, 50 * MILLISECOND);
    // The stale frame arrives in two reads: its start begins the second
    // stage, and once it is dropped the first deadline holds again.
    rig.transport.inject({std::byte{0x7F}, std::byte{0xFF}}, 10 * MILLISECOND);
    rig.transport.inject({std::byte{1}, std::byte{0}, std::byte{0},
                          std::byte{1}, std::byte{0}, std::byte{9}},
                         11 * MILLISECOND);
    rig.run_until(60 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().timeouts, 0U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 6);
}

TEST(ChannelEngine, ABrokenFrameOnASerialLineIsRetried) {
    // D-12: on a serial line a broken answer is tried again.
    Rig rig(channel_of(1, quick_failure(1, 5), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(rig.engine.counts().retries, 1U);
    EXPECT_EQ(rig.engine.counts().broken, 2U);
}

TEST(ChannelEngine, AWorkerThatReadsLateStillEndsTheAnswerByTheCap) {
    // P3: the answer's start arrives at 50 ms, inside the first stage of
    // 100 ms, but the worker reads it only at 250 ms. The answer must end
    // by the second stage counted from the first deadline, not from the
    // late read: its rest at 260 ms is too late, and the answer is broken.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.transport.inject(
        {std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0}},
        50 * MILLISECOND);
    rig.transport.inject(
        {std::byte{0}, std::byte{1}, std::byte{0}, std::byte{9}},
        260 * MILLISECOND);
    rig.transport.stall_next_receive(250 * MILLISECOND);
    rig.run_until(255 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().broken, 1U);
    EXPECT_NE(rig.tags.point(0, 0).value, 9);
}

TEST(ChannelEngine, BytesFoundBeforeASendRestartTheQuietTime) {
    // G3: at 9,600 bit/s unit 2 times out, then starts a 255-byte answer
    // (292 ms) 5 ms after its deadline. The next request, to the healthy
    // unit 1, waits until the line is quiet instead of going out over it:
    // every time-out is unit 2's, and no request collided.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 100), TransportKind::SERIAL);
    channel.line.bit_rate = 9'600;
    Rig rig(std::move(channel), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.transport.collisions(true);
    // Its deadline: the request on the wire (11 bytes, 11.5 ms) plus 100 ms.
    rig.transport.late_burst(2, 117 * MILLISECOND, 292 * MILLISECOND);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.transport.collided(), 0U);
    EXPECT_EQ(rig.engine.counts().timeouts, requests_of(rig.bus, 2));
    EXPECT_EQ(rig.engine.failures().failures(0), 0U);
    EXPECT_EQ(rig.engine.counts().jams, 0U);
}

TEST(ChannelEngine, ALineThatIsNeverQuietIsJammedAndStillPolled) {
    // G3, J6: noise for 10 s on a serial line with `turnaround` 1 s: after
    // 5 s of quiet times that each found bytes the line counts as jammed,
    // once, and requests go out again; the rule is in time, not in rounds.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 100), TransportKind::SERIAL);
    channel.line = LineTiming{.bit_rate = 300, .turnaround_ns = SECOND};
    Rig rig(std::move(channel), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.bus.fault(1, Fault::GARBAGE);  // a broken answer starts a quiet time
    rig.transport.noise(FAST_PERIOD, 20 * SECOND);
    rig.run_until(4 * SECOND);
    const std::size_t before = requests_of(rig.bus, 1);
    EXPECT_EQ(rig.engine.counts().jams, 0U);
    rig.run_until(9 * SECOND);
    EXPECT_EQ(rig.engine.counts().jams, 1U);
    EXPECT_GT(requests_of(rig.bus, 1), before);
}

TEST(ChannelEngine, ADeadBlockOfALiveDeviceRestsWithItsOwnBackOff) {
    // G8: the block at 100 never answers, the one at 0 always does, so the
    // device is never demoted. After 3 failures in a row (demote_after) the
    // block rests 1 s, then 2 s, then 4 s (back-off, doubling to its
    // maximum), tried once at the end of each; its point stays BAD with
    // COMM_FAIL. When it answers again, it is polled at its period.
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0}, {.first = 100}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(0, 3);
    Rig rig(std::move(channel), 1);
    rig.bus.silent_from(1, 100, 100);
    rig.run_until(10 * SECOND);
    // 3 at 0, 200, 400 ms; then at about 1.6, 3.8 and 8.0 s.
    const std::size_t dead_reads = reads_of(rig.bus, 100);
    EXPECT_TRUE(dead_reads == 5 || dead_reads == 6);
    EXPECT_GE(reads_of(rig.bus, 0), 45U);
    EXPECT_GE(rig.engine.counts().rests, 3U);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_TRUE(rig.tags.has_flag(0, 1, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    rig.bus.silent_from(1, 1000, 1000);  // the block answers again
    rig.run_until(20 * SECOND);
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::GOOD);
    const std::size_t before = reads_of(rig.bus, 100);
    rig.run_until(21 * SECOND);
    EXPECT_GE(reads_of(rig.bus, 100) - before, 4U);  // its period again
}

TEST(ChannelEngine, AProbeEndsWhenTheNextPollFallsDue) {
    // G7: default time-outs (1 s), a live unit in a 1 s group and a demoted
    // one, back-off 1 s. A poll falls due within every probe's 1 s; the
    // probe goes in the window before it, its time-out ending there, so the
    // returned unit is found at once and the live period is kept.
    FailureRules rules = quick_failure(0, 1);
    rules.timeout_ns = SECOND;
    rules.backoff_max_ns = SECOND;
    Rig rig(channel_of(2, rules, TransportKind::SERIAL, 1), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(1500 * MILLISECOND);  // demoted at 1 s, probe due at 2 s
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    rig.bus.fault(2, Fault::NONE);
    const std::int64_t due = rig.engine.failures().probe_due_ns(1);
    rig.run_until(due + SECOND);
    EXPECT_NE(rig.state(1), DeviceStatus::DEMOTED);
    EXPECT_LE(longest_gap_after(times_of(rig.bus, 1), 3 * SECOND),
              SECOND + 5 * MILLISECOND);
}

TEST(ChannelEngine, AWindowedProbeThatTimesOutIsNoFailedProbe) {
    // J1: a dead unit's windowed probe gets no answer: its back-off does not
    // double and its due time stands; the floor probe, with the whole
    // time-out, follows 10 time-outs after the due time.
    FailureRules rules = quick_failure(0, 1);
    rules.timeout_ns = SECOND;
    rules.backoff_max_ns = 8 * SECOND;
    Rig rig(channel_of(2, rules, TransportKind::SERIAL, 1), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(1500 * MILLISECOND);  // demoted at 1 s, probe due at 2 s
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    const std::int64_t due = rig.engine.failures().probe_due_ns(1);
    const std::size_t before = requests_of(rig.bus, 2);
    rig.run_until(due + 5 * SECOND);
    EXPECT_EQ(requests_of(rig.bus, 2), before + 1);  // the windowed one
    EXPECT_EQ(rig.engine.failures().probe_due_ns(1), due);
    rig.run_until(due + 10 * SECOND + 1100 * MILLISECOND);
    EXPECT_EQ(requests_of(rig.bus, 2), before + 2);  // and the floor probe
    EXPECT_GT(rig.engine.failures().probe_due_ns(1), due + 10 * SECOND);
}

// The reviewer's run of J1 on `transport`: unit 2 answers in 300 ms (its
// time-out 1 s) on a channel with a 200 ms group; silent from 5 s to 60 s.
DeviceStatus slow_unit_after_its_return(TransportKind transport) {
    CompiledChannel channel = channel_of(2, FailureRules{}, transport);
    channel.connection.lost_after_timeouts = 100;
    Rig rig(std::move(channel), 2);
    rig.transport.latency(2, 300 * MILLISECOND);
    rig.run_until(5 * SECOND);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    rig.bus.fault(2, Fault::NONE);
    rig.run_until(400 * SECOND);
    return rig.state(1);
}

TEST(ChannelEngine, AUnitSlowerThanTheProbeWindowIsStillRecovered) {
    // J1, DI 7.4: no window is long enough for its 300 ms, but the floor
    // probe waits its whole time-out and finds it.
    EXPECT_EQ(slow_unit_after_its_return(TransportKind::SERIAL),
              DeviceStatus::RUNNING);
    EXPECT_EQ(slow_unit_after_its_return(TransportKind::TCP),
              DeviceStatus::RUNNING);
}

// What `slow_unit_among_failing` ends with: unit 2's state, and whether
// units 3 to 5 were still failing (3b).
struct AmongFailing {
    DeviceStatus state = DeviceStatus::DISABLED;
    bool others_failing = false;
};

// The run of `slow_unit_after_its_return` on `transport` with units 3 to 5
// silent from 5 s on too and never demoted.
AmongFailing slow_unit_among_failing(TransportKind transport) {
    CompiledChannel channel = channel_of(5, FailureRules{}, transport);
    channel.connection.lost_after_timeouts = 100;
    for (std::uint32_t device = 2; device < 5; ++device) {
        channel.devices[device].failure.demote_after = 255;
    }
    Rig rig(std::move(channel), 5);
    rig.transport.latency(2, 300 * MILLISECOND);
    rig.run_until(5 * SECOND);
    for (std::uint8_t unit = 2; unit <= 5; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    rig.bus.fault(2, Fault::NONE);
    rig.run_until(400 * SECOND);
    AmongFailing out{.state = rig.state(1), .others_failing = true};
    for (std::uint32_t device = 2; device < 5; ++device) {
        out.others_failing =
            out.others_failing && rig.engine.scheduler().failing(device, 0);
    }
    return out;
}

TEST(ChannelEngine, AUnitSlowerThanTheProbeWindowIsRecoveredAmongFailingUnits) {
    // PR 137's defect 1 under D-283 (#147): the run above with units 3 to 5
    // silent from 5 s on too and never demoted, so that their failing
    // requests wait in 3b all along. The floor probe goes ahead of 3b, waits
    // its whole time-out and finds unit 2.
    for (const TransportKind transport :
         {TransportKind::SERIAL, TransportKind::TCP}) {
        const AmongFailing run = slow_unit_among_failing(transport);
        EXPECT_EQ(run.state, DeviceStatus::RUNNING);
        EXPECT_TRUE(run.others_failing);
    }
}

// --- The C++ delta check: H1 to H7 ------------------------------------------

// A device with a chain: a value at 0 read with its companion at 100 (and
// 150 when `three`), one request each, the value's quality from them.
CompiledChannel chained_device(TransportKind transport, bool three,
                               std::uint8_t demote_after) {
    std::vector<PointSpec> points{{.first = 0, .companions = {1}},
                                  {.first = 100}};
    if (three) {
        points[0].companions = {1, 2};
        points.push_back({.first = 150});
    }
    CompiledChannel channel =
        make_channel({{.name = "d1", .unit_id = 1, .points = points}},
                     ReadRules{.max_units = 4});
    channel.transport = transport;
    channel.devices[0].failure = quick_failure(0, demote_after);
    quality_from_companions(channel, 0, 0);
    return channel;
}

TEST(ChannelEngine, AChainWhoseFirstPartFailsStillWritesItsOtherParts) {
    // H1: a value at 0, its companion at 20 and the companion's own at 40
    // (0 <- 20 <- 40). The unit stops answering register 0 only: 0 is BAD
    // with COMM_FAIL, and 20 and 40 are written GOOD at every cycle, never
    // frozen; no part of a chain rests (K1).
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .companions = {1}},
                                  {.first = 20, .companions = {2}},
                                  {.first = 40}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(0, 3);
    quality_from_companions(channel, 0, 0);
    quality_from_companions(channel, 0, 1);
    Rig rig(std::move(channel), 1);
    rig.run_until(SECOND);
    rig.bus.silent_from(1, 0, 0);
    rig.run_until(10 * SECOND);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    for (std::uint32_t point = 1; point <= 2; ++point) {
        EXPECT_EQ(rig.tags.point(0, point).quality, tag::Quality::GOOD);
        EXPECT_GE(rig.tags.point(0, point).time_ns,
                  SimClock::REALTIME_OFFSET_NS + 9 * SECOND);
    }
    EXPECT_EQ(rig.engine.counts().rests, 0U);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
}

TEST(ChannelEngine, TheQuietTimeAfterATimeOutIncludesTheTurnaround) {
    // H2: 9,600 bit/s 8N1, `turnaround` 18 ms: 3.65 ms plus 18 ms is more
    // than the 20 ms floor, so the next request waits 21.65 ms after the
    // deadline.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line =
        LineTiming{.bit_rate = 9600, .turnaround_ns = 18 * MILLISECOND};
    Rig rig(std::move(channel), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(200 * MILLISECOND);
    EXPECT_EQ(quiet_time_ns(rig.channel.line), 3'645'834 + 18 * MILLISECOND);
    const std::vector<std::int64_t> first = times_of(rig.bus, 1);
    const std::vector<std::int64_t> second = times_of(rig.bus, 2);
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());
    const std::int64_t deadline =
        first.front() + first_byte_deadline_ns(rig.channel.line, 0,
                                               REQUEST_BYTES,
                                               100 * MILLISECOND);
    EXPECT_GE(second.front(), deadline + quiet_time_ns(rig.channel.line));
}

// The retries one broken answer gets on `transport`, retries 2.
std::uint64_t retries_of_a_broken_answer(TransportKind transport) {
    Rig rig(channel_of(1, quick_failure(2, 10), transport), 1);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    return rig.engine.counts().retries;
}

TEST(ChannelEngine, ABrokenAnswerIsRetriedExceptOnTcp) {
    // H3, the ruling on D-12: a broken frame is retried on a serial line and
    // on `rtu_over_tcp`; on `tcp` it closes the connection instead.
    EXPECT_EQ(retries_of_a_broken_answer(TransportKind::SERIAL), 2U);
    EXPECT_EQ(retries_of_a_broken_answer(TransportKind::RTU_OVER_TCP), 2U);
    EXPECT_EQ(retries_of_a_broken_answer(TransportKind::TCP), 0U);
}

TEST(ChannelEngine, ABusyCycleProbeCutsItsChain) {
    // H4: a chain only, so no probe request: the probe is a poll cycle
    // (R8; with no side effect, D-366). Its first part answers busy: the
    // unit recovers, but nothing of that chain is written.
    CompiledChannel side = chain_only(TransportKind::SERIAL);
    ASSERT_FALSE(side.devices[0].plan.probe.has_value());
    Rig rig(std::move(side), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const int written = rig.tags.point(0, 1).writes;
    rig.bus.fault(1, Fault::NONE);
    // The chain's first request.
    rig.bus.busy_at(1, static_cast<std::uint32_t>(
                           rig.channel.devices[0].plan.requests[0].first));
    rig.run_until(3 * SECOND);
    EXPECT_NE(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(rig.tags.point(0, 1).writes, written);
}

TEST(ChannelEngine, DevicesOfTheirOwnUnitsCountApart) {
    // H5: two devices with no shared unit (`OWN_UNIT`): the silent one is
    // demoted, the live one keeps RUNNING.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 3), TransportKind::SERIAL);
    for (CompiledDevice& device : channel.devices) {
        device.unit = CompiledDevice::OWN_UNIT;
    }
    Rig rig(std::move(channel), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
}

TEST(ChannelEngine, AChainCutByADemotionIsNotPublishedAfterTheRecovery) {
    // H6: chain 0, 100, 150 with demote_after 1. The part at 100 times out:
    // the device is demoted with the chain half read, and `publish_states`
    // drops what it held. After the recovery the first chain is published
    // whole; nothing left over makes it overflow.
    Rig rig(chained_device(TransportKind::SERIAL, true, 1), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.bus.silent_from(1, 100, 100);
    rig.run_until(FAST_PERIOD + 200 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    rig.bus.silent_from(1, 1000, 1000);
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.engine.counts().chain_overflows, 0U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, TheGapAfterAGoodAnswerIsExact) {
    // H6: 9,600 bit/s 8E1 with `turnaround` 2 ms: the next request goes out
    // exactly 6.01 ms after the answer's last byte, not earlier.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line = LineTiming{.bit_rate = 9600,
                              .bits_per_char = bits_per_char(8, true, 1),
                              .turnaround_ns = 2 * MILLISECOND};
    Rig rig(std::move(channel), 2);
    rig.run_until(50 * MILLISECOND);
    const std::vector<std::int64_t> first = times_of(rig.bus, 1);
    const std::vector<std::int64_t> second = times_of(rig.bus, 2);
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());
    EXPECT_EQ(second.front() - (first.front() + LATENCY),
              4'010'417 + 2 * MILLISECOND);
}

TEST(ChannelEngine, BytesAfterAFrameOnASerialLineAreDropped) {
    // H6, Q12: on a serial line the bytes after a frame are noise, even when
    // they look like the next answer (transaction id 1, value 77): the next
    // request reads its own answer.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::SERIAL), 1);
    rig.bus.set(1, 0, 0, 5);
    rig.transport.trailing({std::byte{0}, std::byte{1}, std::byte{1},
                            std::byte{0}, std::byte{0}, std::byte{1},
                            std::byte{0}, std::byte{77}});
    rig.run_until(FAST_PERIOD + 50 * MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).value, 5);
    EXPECT_EQ(rig.engine.counts().stale_frames, 0U);
}

TEST(ChannelEngine, AReadOfNothingIsAClose) {
    // H6, Q14: a read that returns OK with 0 bytes is the peer's close.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.transport.empty_read();
    rig.run_until(10 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().losses, 1U);
}

TEST(ChannelEngine, AProbesAnswerDoesNotResetTheReconnectBackOff) {
    // H6, R10: three refused connects grow the back-off to 8 s; the device
    // is demoted on the new connection, its probe answers, and the peer
    // closes before any poll answered: the reconnect waits the grown
    // back-off, not `reconnect.min`.
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 1), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 100;
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.transport.refuse_connects(3, MILLISECOND);
    rig.run_until(7500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::int64_t probe_at = rig.engine.failures().probe_due_ns(0);
    rig.run_until(probe_at - MILLISECOND);
    rig.bus.fault(1, Fault::NONE);
    // The probe step's two checks pass; the next step's check finds it.
    rig.transport.close_by_peer_after_checks(3);
    rig.run_until(probe_at + 20 * SECOND);
    ASSERT_GE(rig.transport.connect_times().size(), 5U);
    EXPECT_GE(rig.transport.connect_times()[4] - probe_at, 8 * SECOND);
}

// The writes of the point of a chain-only device (R8) by its cycle probe
// when the unit comes back, `busy` or answering: the difference between
// just after the probe and just before it.
int written_by_a_cycle_probe(bool busy) {
    Rig rig(chain_only(TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const int before = rig.tags.point(0, 0).writes;
    rig.bus.fault(1, busy ? Fault::BUSY : Fault::NONE);
    rig.bus.set(1, 0, 0, 3);
    const std::int64_t probe_at = rig.engine.failures().probe_due_ns(0);
    rig.run_until(probe_at + 5 * MILLISECOND);
    EXPECT_NE(rig.state(0), DeviceStatus::DEMOTED);
    return rig.tags.point(0, 0).writes - before;
}

TEST(ChannelEngine, ACycleProbePublishesItsSamplesAndABusyOneNothing) {
    // H6, R8: the probe of a device with no probe request is its poll cycle,
    // whose answer is published at once; a busy answer recovers the device
    // and writes nothing.
    EXPECT_EQ(written_by_a_cycle_probe(false), 1);
    EXPECT_EQ(written_by_a_cycle_probe(true), 0);
}

TEST(ChannelEngine, AProbeTheProtocolCannotEncodeCountsAsFailed) {
    // H6, Q11: the probe request cannot be encoded: no byte is sent, and the
    // probe back-off doubles as for a failed probe (1 s, 2 s, 4 s).
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 1), TransportKind::SERIAL);
    ReadPlan& plan = channel.devices[0].plan;
    Request probe = plan.requests[0];
    probe.count = 1000;
    plan.requests.push_back(probe);
    plan.probe = static_cast<std::uint32_t>(plan.requests.size() - 1);
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::size_t sent = requests_of(rig.bus, 1);
    const std::int64_t first = rig.engine.failures().probe_due_ns(0);
    rig.run_until(first + MILLISECOND);
    EXPECT_EQ(rig.engine.failures().probe_due_ns(0) - first, 2 * SECOND);
    rig.run_until(10 * SECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), sent);
}

TEST(ChannelEngine, ARefusedConnectWithinAnOwnCloseKeepsTheTags) {
    // H6, R-17: a partial send closes the connection (our own close, tags
    // kept); the immediate reconnect is refused, the next one 1 s later is
    // within `connect_timeout` (3 s): resumed, and no tag went bad.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.partial_sends(1);
    rig.transport.refuse_connects(1, MILLISECOND);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.engine.counts().own_closes, 1U);
    EXPECT_EQ(rig.engine.counts().refused, 1U);
    EXPECT_EQ(rig.engine.counts().resumed, 1U);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, APollsAnswerEmptiesTheRun) {
    // H6, 7.3: unit 1 dead, unit 2 alive: every answer of unit 2 empties the
    // run, so it never holds more than the time-out since.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 100), TransportKind::TCP);
    channel.connection.lost_after_timeouts = 100;
    Rig rig(std::move(channel), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(3 * SECOND);
    EXPECT_GT(rig.engine.counts().timeouts, 5U);
    EXPECT_LE(rig.engine.failures().timeout_run(), 1U);
}

// Whether an engine accepts a serial line of `bit_rate` and `turnaround`.
bool line_accepted(std::uint32_t bit_rate, std::int64_t turnaround_ns) {
    CompiledChannel channel =
        channel_of(1, quick_failure(0, 5), TransportKind::SERIAL);
    channel.line.bit_rate = bit_rate;
    channel.line.turnaround_ns = turnaround_ns;
    const Rig rig(std::move(channel), 1);
    return rig.engine.status().ok();
}

TEST(ChannelEngine, LineKeysOutsideTheSchemasRangesAreRefused) {
    // H7: CS `baud` 300 to 4,000,000 (0 a stream), `turnaround` 0 to 1 s.
    EXPECT_TRUE(line_accepted(300, 0) && line_accepted(4'000'000, SECOND) &&
                line_accepted(0, 0));
    EXPECT_FALSE(line_accepted(299, 0));
    EXPECT_FALSE(line_accepted(4'000'001, 0));
    EXPECT_FALSE(line_accepted((1U << 31U) + 1U, 0));
    EXPECT_FALSE(line_accepted(9'600, SECOND + 1));
    EXPECT_FALSE(
        line_accepted(9'600, std::numeric_limits<std::int64_t>::max()));
}

TEST(ChannelEngine, BytesAfterTheQuietTimeAreDroppedBeforeTheNextSend) {
    // 7.2, G3: the line fell quiet after a time-out, but the next poll is
    // not due yet; a stray byte arrives in between. When the poll falls due
    // it is found and dropped, a quiet time follows, and the poll goes out
    // at 220 ms: the byte is never read as the start of its answer.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::SERIAL), 1);
    rig.bus.set(1, 0, 0, 8);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(110 * MILLISECOND);  // the time-out, and its quiet time
    rig.bus.fault(1, Fault::NONE);
    rig.transport.inject({std::byte{0xAA}}, 150 * MILLISECOND);
    rig.run_until(FAST_PERIOD + 30 * MILLISECOND);
    EXPECT_EQ(times_of(rig.bus, 1).back(), FAST_PERIOD + MIN_MARGIN_NS);
    EXPECT_EQ(rig.engine.counts().broken, 0U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 8);
}

TEST(ChannelEngine, OnALineWithNoWindowAProbeWaitsTenOfItsCappedTimeOuts) {
    // 7.4, Q4: polls every 50 ms leave no window worth a probe, so a probe
    // waits the floor of 10 time-outs: of the probe's own time-out, capped
    // at 1 s, not of its device's 3 s.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 1), TransportKind::SERIAL);
    channel.poll_groups[0].period_ns = 50 * MILLISECOND;
    channel.devices[1].failure.timeout_ns = 3 * SECOND;
    Rig rig(std::move(channel), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    const std::int64_t due = rig.engine.failures().probe_due_ns(1);
    const std::size_t before = requests_of(rig.bus, 2);
    rig.run_until(due + 10 * SECOND + 100 * MILLISECOND);
    EXPECT_EQ(requests_of(rig.bus, 2), before + 1);
}

TEST(ChannelEngine, ACycleProbeWaitsOneSecondAtMost) {
    // 7.4: the first request of a cycle probe is the probe: it waits at most
    // 1 s, though its device's time-out is 3 s.
    CompiledChannel channel = chain_only(TransportKind::SERIAL);
    channel.devices[0].failure.timeout_ns = 3 * SECOND;
    Rig rig(std::move(channel), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::int64_t due = rig.engine.failures().probe_due_ns(0);
    rig.run_until(due + 1100 * MILLISECOND);
    // The probe failed after 1 s, and the back-off, now 4 s, runs from
    // then: the next probe about 5 s after this one (7 s with a 3 s wait).
    EXPECT_GE(rig.engine.failures().probe_due_ns(0), due + 5 * SECOND);
    EXPECT_LT(rig.engine.failures().probe_due_ns(0),
              due + 5 * SECOND + 100 * MILLISECOND);
}

// When the point of each device `first` to `end` (exclusive) was first seen
// BAD with COMM_FAIL, running `rig` in 10 ms steps to `until_ns`, by the
// simulated clock (a step runs the exchange it started to its end, past
// the loop's time; review P2); 0 when never. Indexed by device.
std::vector<std::int64_t> first_comm_fail(Rig& rig, std::uint32_t first,
                                          std::uint32_t end,
                                          std::int64_t until_ns) {
    std::vector<std::int64_t> bad_at(end, 0);
    for (std::int64_t now = rig.clock.monotonic_ns(); now <= until_ns;
         now += 10 * MILLISECOND) {
        rig.run_until(now);
        for (std::uint32_t device = first; device < end; ++device) {
            if (bad_at[device] == 0 &&
                rig.tags.has_flag(device, 0, Flag::COMM_FAIL)) {
                bad_at[device] = rig.clock.monotonic_ns();
            }
        }
    }
    return bad_at;
}

TEST(ChannelEngine, DeadUnitsGoBadWithinTheirVerdictTimeOnABusyLine) {
    // J2: 10 live units that take 25 ms each fill a 200 ms group; 5 others,
    // RUNNING, die together at 1 s (time-out 100 ms, retries 2). Their
    // retries wait behind the live polls due before them, but each dead
    // unit's point is COMM_FAIL at the latest one period (200 ms, here also
    // the retries' 2 x 100 ms) after its first time-out. Without the rule
    // they are still GOOD at 6 s.
    Rig rig(channel_of(15, quick_failure(2, 3), TransportKind::SERIAL), 15);
    for (std::uint8_t unit = 1; unit <= 10; ++unit) {
        rig.transport.latency(unit, 25 * MILLISECOND);
    }
    rig.run_until(SECOND);
    for (std::uint8_t unit = 11; unit <= 15; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    const std::vector<std::int64_t> bad_at =
        first_comm_fail(rig, 10, 15, 6 * SECOND);
    // From its first request after the death: one time-out, then at most
    // the verdict time (200 ms) and the end of the exchange on the line then
    // (25 ms), within the sampling (10 ms, and 10 ms more for the step that
    // ends between two samples).
    for (std::uint32_t device = 10; device < 15; ++device) {
        const std::vector<std::int64_t> sent =
            times_of(rig.bus, static_cast<std::uint8_t>(device + 1));
        const auto first =
            std::find_if(sent.begin(), sent.end(),
                         [](std::int64_t time) { return time >= SECOND; });
        ASSERT_NE(first, sent.end());
        ASSERT_GT(bad_at[device], 0);
        EXPECT_LE(bad_at[device] - *first,
                  100 * MILLISECOND + 200 * MILLISECOND + 25 * MILLISECOND +
                      20 * MILLISECOND);
    }
    EXPECT_GT(rig.engine.counts().early_verdicts, 0U);
}

// M1: the time from d1's first request after it goes silent at `silent_ns`
// to its point's COMM_FAIL. Nine units read one point each in the 1 s
// group; d1 keeps its unit alive every 300 ms (time-out 200 ms, retries 2:
// verdict bound max(1 s, 2 x 200 ms) = 1 s); the other eight take 100 ms
// each, so a retry of d1, due at its failure, waits behind their polls
// due before it (DI 6.2), about 800 ms.
std::int64_t keepalive_verdict_ns(std::int64_t silent_ns) {
    std::vector<DeviceSpec> specs{{.name = "d1",
                                   .unit_id = 1,
                                   .points = adjacent(0, 1, NORMAL),
                                   .keepalive_ns = 300 * MILLISECOND}};
    for (std::uint8_t unit = 2; unit <= 9; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, NORMAL)});
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure =
        FailureRules{.timeout_ns = 200 * MILLISECOND,
                     .write_timeout_ns = 200 * MILLISECOND,
                     .retries = 2,
                     .demote_after = 3};
    Rig rig(std::move(channel), 9);
    for (std::uint8_t unit = 2; unit <= 9; ++unit) {
        rig.transport.latency(unit, 100 * MILLISECOND);
    }
    rig.run_until(silent_ns);
    rig.bus.fault(1, Fault::SILENT);
    const std::vector<std::int64_t> bad_at =
        first_comm_fail(rig, 0, 1, silent_ns + 8 * SECOND);
    const std::vector<std::int64_t> sent = times_of(rig.bus, 1);
    const auto first =
        std::find_if(sent.begin(), sent.end(),
                     [&](std::int64_t time) { return time > silent_ns; });
    EXPECT_NE(first, sent.end());
    EXPECT_GT(bad_at[0], 0);
    return first == sent.end() ? 0 : bad_at[0] - *first;
}

TEST(ChannelEngine, AKeepAliveTimeOutArmsTheVerdictToo) {
    // M1: whether d1's first request after its death is a poll or a
    // keep-alive (silent at ten offsets within one period), its point is
    // COMM_FAIL within the bound of that first time-out: 200 ms, the 1 s
    // bound, the exchange on the line then (100 ms) and the sampling. Before,
    // a keep-alive's time-out armed nothing, and the point waited for the
    // end of its retries, about 2.2 s.
    for (std::int64_t offset = 0; offset < SECOND;
         offset += 100 * MILLISECOND) {
        EXPECT_LE(keepalive_verdict_ns(3 * SECOND + offset),
                  200 * MILLISECOND + SECOND + 130 * MILLISECOND)
            << "silent at " << (3 * SECOND + offset) / MILLISECOND << " ms";
    }
}

// M4: d1 reads two blocks (registers 0 and 20) in the 1 s group, with
// `demote_after` 1; `dead` of them stops answering at 2 s, the other keeps
// answering. Returns whether d1 was RUNNING again after its first demotion
// (sampled every 100 ms to 60 s).
bool returns_with_dead_block(std::uint32_t dead) {
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .group = NORMAL},
                                  {.first = 20, .group = NORMAL}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 1);
    Rig rig(std::move(channel), 1);
    rig.run_until(2 * SECOND);
    rig.bus.silent_from(1, dead, dead);
    bool demoted = false;
    for (std::int64_t now = 2 * SECOND; now <= 60 * SECOND;
         now += 100 * MILLISECOND) {
        rig.run_until(now);
        demoted = demoted || rig.state(0) == DeviceStatus::DEMOTED;
        if (demoted && rig.state(0) == DeviceStatus::RUNNING) {
            return true;
        }
    }
    EXPECT_TRUE(demoted);
    return false;
}

// The register the probe request of d1 above reads.
std::uint32_t probe_register() {
    const CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .group = NORMAL},
                                  {.first = 20, .group = NORMAL}}}},
                     ReadRules{.max_units = 4});
    const ReadPlan& plan = channel.devices[0].plan;
    EXPECT_TRUE(plan.probe.has_value());
    const std::uint32_t point =
        plan.requests[plan.probe.value_or(0)].points.front();
    return point == 0 ? 0 : 20;
}

TEST(ChannelEngine, TheProbeRequestDecidesWhetherADemotedDeviceReturns) {
    // M4, D-138: with `demote_after` 1 any dead block demotes its device.
    // When the dead block is the probe request, the probe never answers and
    // the device stays DEMOTED, its points BAD with COMM_FAIL, although its
    // other block would answer: the probe request is the device's verdict.
    // When the other block is dead, the probe answers and the device is
    // polled again, and demoted again by the dead block (it flaps, G6).
    const std::uint32_t probe = probe_register();
    EXPECT_FALSE(returns_with_dead_block(probe));
    EXPECT_TRUE(returns_with_dead_block(probe == 0 ? 20 : 0));
}

// M6: a unit of five blocks (registers 0, 20, 40, 60, 80) in the 1 s group
// dies at 2 s beside a live unit (default keys: time-out 1 s, retries 2,
// `demote_after` 3). Each block's J2 bound runs from its own first
// time-out, and the blocks are asked one after the other, each with its
// retries (Q1); the third failed request demotes the unit, which writes
// every point COMM_FAIL.
TEST(ChannelEngine, TheLastBlockOfADeadUnitGoesBadByItsDemotion) {
    std::vector<PointSpec> points;
    for (std::uint32_t block = 0; block < 5; ++block) {
        points.push_back({.first = block * 20, .group = NORMAL});
    }
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = points},
         {.name = "d2", .unit_id = 2, .points = adjacent(0, 1, NORMAL)}},
        ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    Rig rig(std::move(channel), 2);
    rig.run_until(2 * SECOND);
    rig.bus.fault(1, Fault::SILENT);
    std::array<std::int64_t, 5> bad_at{};
    for (std::int64_t now = 2 * SECOND; now <= 40 * SECOND;
         now += 10 * MILLISECOND) {
        rig.run_until(now);
        for (std::uint32_t point = 0; point < 5; ++point) {
            if (bad_at.at(point) == 0 &&
                rig.tags.has_flag(0, point, Flag::COMM_FAIL)) {
                bad_at.at(point) = rig.clock.monotonic_ns();
            }
        }
    }
    const std::int64_t last = *std::max_element(bad_at.begin(), bad_at.end());
    // Measured by the simulated clock: 9.0 s. The bound (review P2): one
    // period, then `demote_after` x (1 + `retries`) x (time-out + quiet
    // time), 1 s + 9 x 1 s on tcp.
    EXPECT_LE(last - 2 * SECOND, SECOND + 9 * SECOND + 100 * MILLISECOND);
    for (const std::int64_t time : bad_at) {
        EXPECT_GT(time, 0);
    }
    EXPECT_EQ(rig.state(0), DeviceStatus::DEMOTED);
}

TEST(ChannelEngine, FloorProbesOfAFasterGroupLeaveTheLiveUnitsTheirPeriod) {
    // N1, the lead's ruling: tcp, 20 units of the 200 ms group dead from
    // the start, 5 live in the 1 s group (default keys). After the dead are
    // demoted their floor probes, all due together and of a higher group,
    // go one in PROBE_FLOOR + 1 probe time-outs: a live unit waits at most
    // its period and one probe time-out (1 s) at every round, for 2,000 s.
    // Before, the floor probes took 21 s of every 311 s.
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= 25; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, unit <= 20 ? FAST : NORMAL)});
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    Rig rig(std::move(channel), 25);
    for (std::uint8_t unit = 1; unit <= 20; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    std::int64_t demoted_at = 0;
    for (std::int64_t now = SECOND; now <= 2'000 * SECOND && demoted_at == 0;
         now += SECOND) {
        rig.run_until(now);
        bool all = true;
        for (std::uint32_t device = 0; device < 20; ++device) {
            all = all && rig.state(device) == DeviceStatus::DEMOTED;
        }
        demoted_at = all ? now : 0;
    }
    ASSERT_GT(demoted_at, 0);
    rig.run_until(2'000 * SECOND);
    std::int64_t worst = 0;
    for (std::uint8_t unit = 21; unit <= 25; ++unit) {
        worst = std::max(
            worst, longest_gap_after(times_of(rig.bus, unit), demoted_at));
    }
    EXPECT_LE(worst, SECOND + SECOND + 50 * MILLISECOND);
    // The dead are still probed: each at the latest every 20 x 11 probe
    // time-outs beyond its back-off.
    EXPECT_GT(times_of(rig.bus, 1).back(), 1'500 * SECOND);
}

TEST(ChannelEngine, AReturnedDeviceIsPolledOncePerPeriod) {
    // P1, DI 6.6: tcp, blocks at 0 and 40 in the 10 s group, 40 a side-
    // effect read; the unit is silent from 25 s to 31 s and is demoted.
    // Once probed back, its groups are due at once and then a period after
    // that cycle started: one side-effect read, not two in 2 ms (before,
    // `complete_cycle` made the next cycle due at once again).
    ReadRules rules{.max_units = 4};
    rules.ranges = {ReadRange{.kind = ReadRange::Kind::SIDE_EFFECT,
                              .unit_id = 1,
                              .first = 40,
                              .last = 40}};
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .group = SLOW},
                                  {.first = 40, .group = SLOW}}}},
                     rules);
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 1);
    Rig rig(std::move(channel), 1);
    rig.bus.side_effect(1, 0, 40, 40);
    rig.run_until(25 * SECOND);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(31 * SECOND);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(60 * SECOND);
    std::vector<std::int64_t> reads;
    for (const LoggedRequest& request : rig.bus.log()) {
        if (request.first == 40 && request.time_ns > 31 * SECOND) {
            reads.push_back(request.time_ns);
        }
    }
    ASSERT_GE(reads.size(), 2U);
    for (std::size_t index = 1; index < reads.size(); ++index) {
        EXPECT_GE(reads[index] - reads[index - 1], 9 * SECOND)
            << "read " << index << " at " << reads[index] / MILLISECOND
            << " ms";
    }
}

TEST(ChannelEngine, AnAnsweredRetryCancelsTheVerdict) {
    // P3, J2: d1 polls one point every 1 s (time-out 200 ms, retries 2:
    // verdict 1 s after the first time-out). Its unit is silent only around
    // its poll at 3 s; the retry, 200 ms later, is answered. The verdict is
    // cancelled: the point never shows COMM_FAIL, also past the verdict's
    // time.
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, NORMAL)}},
        ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure =
        FailureRules{.timeout_ns = 200 * MILLISECOND,
                     .write_timeout_ns = 200 * MILLISECOND,
                     .retries = 2,
                     .demote_after = 3};
    Rig rig(std::move(channel), 1);
    rig.run_until(2'950 * MILLISECOND);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(3'150 * MILLISECOND);
    rig.bus.fault(1, Fault::NONE);
    bool comm_fail = false;
    for (std::int64_t now = 3'150 * MILLISECOND; now <= 6 * SECOND;
         now += 10 * MILLISECOND) {
        rig.run_until(now);
        comm_fail = comm_fail || rig.tags.has_flag(0, 0, Flag::COMM_FAIL);
    }
    EXPECT_EQ(rig.engine.counts().timeouts, 1U);
    EXPECT_EQ(rig.engine.counts().retries, 1U);
    EXPECT_FALSE(comm_fail);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, ADemotedUnitOfASlowerGroupIsFoundOnASaturatedLine) {
    // P4, N1: tcp, four live units fill the 200 ms group (60 ms each, so a
    // request of it is always due); unit 5, of the 10 s group, is demoted
    // and returns at 600 s. Its probe past its floor goes ahead of
    // the due polls whatever its group's priority, so it is found within
    // its back-off (300 s at most), the floor (10 s) and the spacing (11 s).
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= 5; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, unit <= 4 ? FAST : SLOW)});
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    Rig rig(std::move(channel), 5);
    // Demoted first, on a line with room (in the contract's order a 10 s
    // group gets no turn while a 200 ms group is always due); then the
    // 200 ms group fills the line.
    rig.bus.fault(5, Fault::SILENT);
    rig.run_until(120 * SECOND);
    ASSERT_EQ(rig.state(4), DeviceStatus::DEMOTED);
    for (std::uint8_t unit = 1; unit <= 4; ++unit) {
        rig.transport.latency(unit, 60 * MILLISECOND);
    }
    rig.run_until(600 * SECOND);
    ASSERT_EQ(rig.state(4), DeviceStatus::DEMOTED);
    rig.bus.fault(5, Fault::NONE);
    rig.run_until(600 * SECOND + 325 * SECOND);
    // Found: its probe answered and it is polled again. Its 10 s poll then
    // waits behind the always-due 200 ms group, the contract's order (a
    // known limit, D-138): it is INITIALISING, its point not yet GOOD.
    EXPECT_NE(rig.state(4), DeviceStatus::DEMOTED);
    EXPECT_NE(rig.tags.point(4, 0).quality, tag::Quality::GOOD);
}

TEST(ChannelEngine, ADemotedUnitIsFoundAgainOnASaturatedLine) {
    // J3: 30 units that take 40 ms each fill a 1 s group, so a request is
    // always due. Units 26 to 30 are dead; unit 30 returns at 1,800 s: its
    // probe, past its floor, takes one turn in the order of service as a
    // due poll of its group, and finds it. In the contract's order a live
    // unit waits its period and the requests due before it, here at most
    // one 1 s request of each dead unit (D-138; the hold is #147).
    CompiledChannel channel =
        channel_of(30, FailureRules{}, TransportKind::SERIAL, 1);
    channel.line.bit_rate = 9'600;
    Rig rig(std::move(channel), 30);
    for (std::uint8_t unit = 1; unit <= 30; ++unit) {
        rig.transport.latency(unit, 40 * MILLISECOND);
    }
    for (std::uint8_t unit = 26; unit <= 30; ++unit) {
        rig.bus.fault(unit, Fault::SILENT);
    }
    rig.run_until(1'800 * SECOND);
    ASSERT_EQ(rig.state(29), DeviceStatus::DEMOTED);
    rig.bus.fault(30, Fault::NONE);
    rig.run_until(2'200 * SECOND);
    EXPECT_EQ(rig.state(29), DeviceStatus::RUNNING);
    std::int64_t worst = 0;
    for (std::uint8_t unit = 1; unit <= 25; ++unit) {
        worst = std::max(
            worst, longest_gap_after(times_of(rig.bus, unit), 60 * SECOND));
    }
    EXPECT_LE(worst, 6 * SECOND + 300 * MILLISECOND);
}

TEST(ChannelEngine, NoPartOfAChainRestsNotEvenTheLast) {
    // K1, the lead's ruling: chain 0 <- 20 <- 40, the request at 40 (the
    // chain's last) unanswered from 1 s. Nothing of the chain rests: it is
    // read whole every period, 0 keeps its fresh value, 20 goes BAD through
    // its companion, 40 is COMM_FAIL, and the chain never overflows.
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .companions = {1}},
                                  {.first = 20, .companions = {2}},
                                  {.first = 40}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(0, 3);
    quality_from_companions(channel, 0, 1);
    Rig rig(std::move(channel), 1);
    rig.run_until(SECOND);
    rig.bus.silent_from(1, 40, 40);
    rig.run_until(30 * SECOND);
    rig.bus.set(1, 0, 0, 21);
    rig.run_until(60 * SECOND);
    EXPECT_EQ(rig.engine.counts().rests, 0U);
    EXPECT_EQ(rig.engine.counts().chain_overflows, 0U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 21);
    EXPECT_GE(rig.tags.point(0, 0).time_ns,
              SimClock::REALTIME_OFFSET_NS + 59 * SECOND);
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 2, Flag::COMM_FAIL));
}

TEST(ChannelEngine, AFailedPartOfABusyCutChainStillGoesBad) {
    // K4: the chain's first request (at 0) answers busy and its second (at
    // 20) is unanswered: nothing of the chain is published, but the point
    // at 20 goes BAD with COMM_FAIL at the end of the chain.
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 20}}}},
        ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(0, 100);
    Rig rig(std::move(channel), 1);
    rig.run_until(SECOND);
    rig.bus.busy_at(1, 0);  // every chain from now on is cut
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.tags.point(0, 1).quality, tag::Quality::GOOD);
    rig.bus.silent_from(1, 20, 20);
    // Long before the 100 failures that would demote the device.
    rig.run_until(3 * SECOND);
    EXPECT_NE(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_TRUE(rig.tags.has_flag(0, 1, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);
}

// K2: serial; unit 1 live in the 200 ms group, unit 2 with a 500 ms
// time-out answering after `latency_ns`, silent from 1 s to 30 s. Its state
// at `check_ns`.
DeviceStatus unit_answering_after(std::int64_t latency_ns,
                                  std::int64_t check_ns) {
    FailureRules rules;
    rules.timeout_ns = 500 * MILLISECOND;
    Rig rig(channel_of(2, rules, TransportKind::SERIAL), 2);
    rig.transport.latency(2, latency_ns);
    rig.run_until(SECOND);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(30 * SECOND);
    EXPECT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    rig.bus.fault(2, Fault::NONE);
    rig.run_until(check_ns);
    return rig.state(1);
}

TEST(ChannelEngine, AProbeCutShortIsNoFailureForASlowUnit) {
    // K2: answering after 190 ms, longer than any window before the next
    // 200 ms poll: found by the floor probe (10 x 500 ms after its due
    // time); answering after 50 ms, by a windowed probe; both within their
    // probe back-off of the return.
    EXPECT_EQ(unit_answering_after(190 * MILLISECOND, 120 * SECOND),
              DeviceStatus::RUNNING);
    EXPECT_EQ(unit_answering_after(50 * MILLISECOND, 90 * SECOND),
              DeviceStatus::RUNNING);
}

// --- K6: the surviving mutants of the final pass --------------------------

TEST(ChannelEngine, AGatewayAnswerProvesTheConnection) {
    // K6, the revised ruling: the gateway's "did not respond" is a valid
    // answer since the connect, so an own close then (a partial send)
    // reconnects at once, not after the 1 s back-off.
    Rig rig(channel_of(1, quick_failure(0, 100), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::UNREACHABLE);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.partial_sends(1);
    rig.run_until(FAST_PERIOD + 50 * MILLISECOND);
    ASSERT_EQ(rig.transport.connect_times().size(), 2U);
    EXPECT_LE(rig.transport.connect_times()[1], FAST_PERIOD + MILLISECOND);
}

// A device with a live block at 0 and a dead one at 100, serial, demote_after
// 3, back-off 4 s to 8 s.
Rig& dead_block_rig(std::unique_ptr<Rig>& rig) {
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0}, {.first = 100}}}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::SERIAL;
    channel.devices[0].failure = quick_failure(0, 3);
    channel.devices[0].failure.backoff_ns = 4 * SECOND;
    channel.devices[0].failure.backoff_max_ns = 8 * SECOND;
    rig = std::make_unique<Rig>(std::move(channel), 1);
    rig->bus.silent_from(1, 100, 100);
    return *rig;
}

TEST(ChannelEngine, AReconnectEndsEveryRest) {
    // K6, G8: the dead block rests from about 400 ms for 4 s; the peer closes
    // at 600 ms and the reconnect, 1 s later, ends the rest in the engine
    // and in the scheduler: the block is read again at its period, 3 times
    // before it rests again.
    std::unique_ptr<Rig> holder;
    Rig& rig = dead_block_rig(holder);
    rig.run_until(600 * MILLISECOND);
    ASSERT_EQ(rig.engine.counts().rests, 1U);
    rig.transport.close_by_peer();
    rig.run_until(1500 * MILLISECOND);
    const std::size_t before = reads_of(rig.bus, 100);
    rig.run_until(3 * SECOND);
    EXPECT_GE(rig.engine.counts().connects, 2U);
    EXPECT_GE(reads_of(rig.bus, 100) - before, 3U);
}

TEST(ChannelEngine, AnAnsweredBlockStartsItsRestOver) {
    // K6, G8: the block rests, answers at the end of its rest, and dies
    // again: it is read 3 times more before it rests, with its back-off
    // back at 4 s.
    std::unique_ptr<Rig> holder;
    Rig& rig = dead_block_rig(holder);
    rig.run_until(SECOND);
    ASSERT_EQ(rig.engine.counts().rests, 1U);
    rig.bus.silent_from(1, 1000, 1000);  // it answers
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.tags.point(0, 1).quality, tag::Quality::GOOD);
    rig.bus.silent_from(1, 100, 100);  // and dies again
    const std::size_t before = reads_of(rig.bus, 100);
    rig.run_until(7 * SECOND);
    EXPECT_GE(reads_of(rig.bus, 100) - before, 3U);
    EXPECT_EQ(rig.engine.counts().rests, 2U);
}

TEST(ChannelEngine, ACycleProbeHasNoWindow) {
    // K6, G7: a demoted device with no probe request (a chain only) and a
    // live one in a 1 s group: the cycle probe has no window, so it goes at
    // its floor, 10 time-outs after its due time.
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {{.first = 0, .group = 1, .companions = {1}},
                     {.first = 100, .group = 1}}},
         {.name = "d2", .unit_id = 2, .points = adjacent(0, 1, 1)}},
        ReadRules{.max_units = 4});
    quality_from_companions(channel, 0, 0);
    ASSERT_FALSE(channel.devices[0].plan.probe.has_value());
    channel.transport = TransportKind::SERIAL;
    for (CompiledDevice& device : channel.devices) {
        device.failure = quick_failure(0, 1);
        device.failure.timeout_ns = SECOND;
    }
    Rig rig(std::move(channel), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(1500 * MILLISECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    const std::int64_t due = rig.engine.failures().probe_due_ns(0);
    const std::size_t before = requests_of(rig.bus, 1);
    rig.run_until(due + 10 * SECOND - MILLISECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), before);
    rig.run_until(due + 12 * SECOND);
    EXPECT_EQ(requests_of(rig.bus, 1), before + 1);
}

TEST(ChannelEngine, AQuietLineStartsTheJamTimeOver) {
    // K6, J6: noise for 3 s, a quiet second, noise for 3 s again: neither
    // episode lasts the 5 s of a jam.
    Rig rig(channel_of(1, quick_failure(0, 100), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::GARBAGE);  // every answer starts a quiet time
    rig.transport.noise(200 * MILLISECOND, 3200 * MILLISECOND);
    rig.transport.noise(4200 * MILLISECOND, 7200 * MILLISECOND);
    rig.run_until(8 * SECOND);
    EXPECT_EQ(rig.engine.counts().jams, 0U);
}

TEST(ChannelEngine, APeerCloseJustBeforeTheSendSendsNothing) {
    // 7.3: the peer's close is learnt in the instant between the boundary's
    // check and the send; a send would be accepted after the FIN, so the
    // engine asks again before it writes.
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    const std::uint64_t requests = rig.engine.counts().requests;
    // One step at the poll's due time: its boundary check answers false.
    rig.clock.advance_to(FAST_PERIOD);
    rig.transport.close_by_peer_after_checks(1);
    (void)rig.engine.step();
    EXPECT_EQ(rig.engine.counts().requests, requests);
    EXPECT_EQ(rig.engine.counts().losses, 1U);
}

TEST(ChannelEngine, AProbeTimeOutAbove1sIsBoundedTo1sInTheBudget) {
    // 7.4: a probe waits at most 1 s, and the budget reckons with that, not
    // with the device's 3 s time-out. The live unit's 2 s group leaves 1 s
    // of idle time in every period: probes go in it, not only after the
    // floor of 10 time-outs.
    CompiledChannel channel =
        channel_of(2, quick_failure(0, 1), TransportKind::SERIAL, 1);
    channel.poll_groups[1].period_ns = 2 * SECOND;
    channel.devices[1].failure.timeout_ns = 3 * SECOND;
    Rig rig(std::move(channel), 2);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.state(1), DeviceStatus::DEMOTED);
    const std::size_t before = requests_of(rig.bus, 2);
    rig.run_until(20 * SECOND);
    EXPECT_GE(requests_of(rig.bus, 2), before + 3);
}

// --- DI 10: a stop gives up a read in flight and a connect -------------------

TEST(ChannelEngine, AnAbandonedReadCountsNothingAndKeepsTheValues) {
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    const int writes = rig.tags.point(0, 0).writes;
    const EngineCounts before = rig.engine.counts();
    rig.transport.abandon();
    rig.run_until(5 * FAST_PERIOD);
    // Requests were sent and given up: no time-out, no retry, no loss, no
    // tag write, and the device is still RUNNING (R-14).
    EXPECT_GT(rig.engine.counts().requests, before.requests);
    EXPECT_EQ(rig.engine.counts().timeouts, before.timeouts);
    EXPECT_EQ(rig.engine.counts().retries, before.retries);
    EXPECT_EQ(rig.engine.counts().losses, before.losses);
    EXPECT_EQ(rig.tags.point(0, 0).writes, writes);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.state(0), DeviceStatus::RUNNING);
}

TEST(ChannelEngine, AnAbandonedConnectIsNoFailure) {
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.transport.abandon();
    rig.run_until(3 * SECOND);
    EXPECT_EQ(rig.engine.counts().refused, 0U);
    EXPECT_EQ(rig.engine.counts().connects, 0U);
    // Not written COMM_FAIL by a connect that failed: never connected.
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
}

TEST(ChannelEngine, ASeededPointKeepsItsValueThroughACommFail) {
    // Review M4: the value the tag held after 9.1 is the point's last
    // value, so a COMM_FAIL before the first read writes it, not 0.
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.engine.seed_point(0, 0, int64_value(11));
    rig.engine.seed_point(9, 9, int64_value(5));  // out of range: ignored
    rig.transport.refuse_connects(1, 10 * MILLISECOND);
    rig.run_until(500 * MILLISECOND);
    ASSERT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 0).value, 11);
}

TEST(ChannelEngine, ASeededSubstituteKeepsSubstitutedThroughACommFail) {
    // Review R1 of PR 157, across a restart: a stored substitute keeps its
    // flag on the writes that keep its value; a plain value gets none.
    Rig rig(channel_of(2, quick_failure(2, 3), TransportKind::TCP), 2);
    rig.engine.seed_point(0, 0, int64_value(11), true);
    rig.engine.seed_point(1, 0, int64_value(12), false);
    rig.transport.refuse_connects(1, 10 * MILLISECOND);
    rig.run_until(500 * MILLISECOND);
    ASSERT_TRUE(rig.tags.has_flag(0, 0, Flag::COMM_FAIL));
    EXPECT_EQ(rig.tags.point(0, 0).value, 11);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::SUBSTITUTED));
    ASSERT_TRUE(rig.tags.has_flag(1, 0, Flag::COMM_FAIL));
    EXPECT_FALSE(rig.tags.has_flag(1, 0, Flag::SUBSTITUTED));
}

TEST(ChannelEngine, FewerCapsThanDevicesRefuseTheChannel) {
    CompiledChannel channel =
        channel_of(2, quick_failure(2, 3), TransportKind::TCP);
    SimBus bus = bus_of_units(2);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    const std::array<DeviceCaps, 1> caps{
        protocol.device_caps(channel.devices[0])};
    const ChannelEngine engine(channel, protocol, transport, clock, tags, caps);
    EXPECT_FALSE(engine.status().ok());
}

// --- 11.1: the counts behind the system tags (D-146) -----------------------

TEST(ChannelEngine, AnAnsweringDeviceCountsItsRequestsAndResponseTime) {
    Rig rig(channel_of(2, quick_failure(2, 3), TransportKind::TCP), 2);
    rig.run_until(10 * FAST_PERIOD - MILLISECOND);
    const DeviceCounts& counts = rig.engine.device_counts(0);
    EXPECT_EQ(counts.requests, requests_of(rig.bus, 1));
    EXPECT_EQ(rig.engine.device_counts(1).requests, requests_of(rig.bus, 2));
    EXPECT_GE(counts.requests, 10U);
    EXPECT_EQ(counts.errors, 0U);
    EXPECT_EQ(counts.timeouts, 0U);
    EXPECT_GT(counts.last_ok_time_ns, 0);
    // The loopback answers each request whole after LATENCY.
    EXPECT_DOUBLE_EQ(rig.engine.response_ms(0), 1.0);
    // Both devices' requests of the complete seconds, over 10 s: not those
    // of the running second (review S1).
    const std::int64_t now = rig.clock.monotonic_ns();
    const std::size_t complete = requests_before(rig.bus, now - (now % SECOND));
    ASSERT_GT(complete, 0U);
    EXPECT_DOUBLE_EQ(rig.engine.requests_per_s(now),
                     static_cast<double>(complete) / 10.0);
    EXPECT_EQ(rig.engine.points_absent(0), 0U);
}

TEST(ChannelEngine, ASilentDeviceCountsEveryAttemptAsATimeOut) {
    Rig rig(channel_of(2, quick_failure(2, 100), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(2 * SECOND);
    const DeviceCounts& counts = rig.engine.device_counts(0);
    EXPECT_GE(counts.requests, 3U);
    EXPECT_EQ(counts.timeouts, counts.requests);  // retries included
    EXPECT_EQ(counts.errors, 0U);
    EXPECT_EQ(counts.last_ok_time_ns, 0);
    EXPECT_DOUBLE_EQ(rig.engine.response_ms(0), 0.0);  // nothing answered
    EXPECT_EQ(rig.engine.device_counts(1).timeouts, 0U);
}

// True when every one of at least 5 requests was refused: an error and a
// refusal, never an exception or a time-out.
::testing::AssertionResult only_refused(const DeviceCounts& counts) {
    if (counts.refusals >= 5 && counts.errors == counts.refusals &&
        counts.errors == counts.requests && counts.exceptions == 0 &&
        counts.timeouts == 0) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "requests " << counts.requests << ", errors " << counts.errors
           << ", refusals " << counts.refusals << ", exceptions "
           << counts.exceptions << ", time-outs " << counts.timeouts;
}

TEST(ChannelEngine, BusyAndGatewayAnswersAreRefusalsAndErrors) {
    Rig rig(channel_of(2, quick_failure(0, 100), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::BUSY);
    rig.bus.fault(2, Fault::UNREACHABLE);
    rig.run_until(5 * FAST_PERIOD - MILLISECOND);
    EXPECT_TRUE(only_refused(rig.engine.device_counts(0)));  // busy
    EXPECT_TRUE(only_refused(rig.engine.device_counts(1)));  // gateway
}

TEST(ChannelEngine, AnAbsentAnswerIsAnExceptionAndItsPointsAreAbsent) {
    Rig rig(channel_of(1, quick_failure(0, 100), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::ABSENT);
    rig.run_until(3 * FAST_PERIOD - MILLISECOND);
    const DeviceCounts& counts = rig.engine.device_counts(0);
    EXPECT_GE(counts.exceptions, 1U);
    EXPECT_EQ(counts.errors, counts.exceptions);
    EXPECT_EQ(counts.refusals, 0U);
    EXPECT_EQ(rig.engine.points_absent(0), 1U);
}

TEST(ChannelEngine, ABrokenAnswerIsAnError) {
    // A serial line: a broken frame is retried, not a close (7.3).
    Rig rig(channel_of(1, quick_failure(0, 100), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::GARBAGE);
    rig.run_until(3 * FAST_PERIOD - MILLISECOND);
    const DeviceCounts& counts = rig.engine.device_counts(0);
    EXPECT_GE(counts.errors, 3U);
    EXPECT_EQ(counts.errors, rig.engine.counts().broken);
    EXPECT_EQ(counts.exceptions + counts.refusals + counts.timeouts, 0U);
}

TEST(ChannelEngine, TheLinkIsToldBeforeAConnectAndAfterALoss) {
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.transport.refuse_connects(1, 10 * MILLISECOND);
    rig.run_until(500 * MILLISECOND);
    EXPECT_EQ(rig.tags.links(),
              (std::vector<ChannelLink>{ChannelLink::CONNECTING,
                                        ChannelLink::DISCONNECTED}));
    EXPECT_EQ(rig.engine.link(), ChannelLink::DISCONNECTED);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(rig.engine.link(), ChannelLink::CONNECTED);
    rig.transport.close_by_peer();
    rig.run_until(2 * SECOND + 100 * MILLISECOND);
    EXPECT_EQ(rig.tags.links(),
              (std::vector<ChannelLink>{
                  ChannelLink::CONNECTING, ChannelLink::DISCONNECTED,
                  ChannelLink::CONNECTING, ChannelLink::CONNECTED,
                  ChannelLink::DISCONNECTED}));
}

// --- 11.3: the events of the log (D-149) ----------------------------------

// The count of `device`'s events of `kind` since the last take, and the
// record in `out`.
std::uint64_t taken(ChannelEngine& engine, std::uint32_t device,
                    DeviceEvent kind, EventRecord* out = nullptr) {
    EventRecord record;
    if (!engine.take_event(device, kind, record)) {
        return 0;
    }
    if (out != nullptr) {
        *out = record;
    }
    return record.count;
}

std::uint64_t taken(ChannelEngine& engine, ChannelEvent kind,
                    EventRecord* out = nullptr) {
    EventRecord record;
    if (!engine.take_channel_event(kind, record)) {
        return 0;
    }
    if (out != nullptr) {
        *out = record;
    }
    return record.count;
}

TEST(EngineEvents, ADemotionAndItsRecoveryAreNotedOnceEach) {
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::SERIAL), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 1U);
    // Failed probes are no new demotion.
    rig.run_until(5 * SECOND);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(15 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
}

TEST(EngineEvents, ARefusalOfServiceAndItsEndAreNotedOncePerEpisode) {
    // DI 11.3 (0.19, D-278): entering REFUSING is noted once, not again for
    // refused probes or after a reconnect; the answer that ends it is noted
    // once; a second episode is noted again.
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::REFUSES_SERVICE);
    rig.run_until(11 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::REFUSING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 1U);
    rig.run_until(15 * SECOND);  // refused probes
    rig.transport.close_by_peer();
    rig.run_until(20 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::REFUSING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::SERVING), 0U);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(30 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::SERVING), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 0U);
    // Neither a demotion nor a recovery.
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    rig.bus.fault(1, Fault::REFUSES_SERVICE);
    rig.run_until(45 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::REFUSING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 1U);
}

// Demotes device 0 (unit 1 silent), then has unit 1 refuse service and
// runs until a probe has recovered it to INITIALISING; returns that time.
std::int64_t refused_probe(Rig& rig) {
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    rig.bus.fault(1, Fault::REFUSES_SERVICE);
    std::int64_t when = 500 * MILLISECOND;
    while (rig.state(0) == DeviceStatus::DEMOTED && when < 5 * SECOND) {
        when += 10 * MILLISECOND;
        rig.run_until(when);
    }
    return when;
}

TEST(EngineEvents, ARefusedProbeIsNoRecoveryAndRefusingEndsTheDemotion) {
    // The owner's ruling on #364 (11.3, D-278): demoted, then a probe
    // answered with a refusal: INITIALISING but no "recovered"; a full
    // period of refusals then logs "refusing service", which ends the
    // demoted episode without a "recovered".
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    const std::int64_t when = refused_probe(rig);
    ASSERT_EQ(rig.state(0), DeviceStatus::INITIALISING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    rig.run_until(when + 11 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::REFUSING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    // Serving again ends the refusal only: the demotion was ended.
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(when + 25 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::SERVING), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
}

TEST(EngineEvents, ARefusedProbeThenAnAnswerIsOneRecovery) {
    // Demoted, a probe answered with a refusal (no "recovered"), then an
    // answer with values: "recovered" once, and no "refusing service".
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    const std::int64_t when = refused_probe(rig);
    ASSERT_EQ(rig.state(0), DeviceStatus::INITIALISING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 1U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    rig.bus.fault(1, Fault::NONE);
    rig.run_until(when + 2 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 1U);
    rig.run_until(when + 15 * SECOND);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::REFUSING), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
}

TEST(EngineEvents, AReconnectIsNoNewDemotionAndALossIsNoted) {
    Rig rig(channel_of(2, quick_failure(0, 1), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 1U);
    rig.transport.close_by_peer();
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::DEMOTED);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::DEMOTED), 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::RECOVERED), 0U);
    EventRecord lost;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::LOST, &lost), 1U);
    EXPECT_TRUE(lost.has_details);
    EXPECT_EQ(lost.reason, static_cast<std::uint8_t>(CloseReason::PEER));
    EXPECT_EQ(taken(rig.engine, ChannelEvent::CLOSED), 0U);
}

// DI 11.3, 0.27: each open of a serial port is noted with the RS-485
// settings its transport read, the port's path the transport's, the first open
// and a reopen after the port was lost alike; a stream's connect is not.
TEST(EngineEvents, EachOpenOfASerialPortIsNotedWithItsRs485Settings) {
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::SERIAL), 1);
    const Rs485 rs485_on{.state = Rs485::State::ON,
                         .rts_on_send = true,
                         .delay_before_ms = 2,
                         .delay_after_ms = 3};
    rig.transport.report_rs485(rs485_on, "/dev/ttyS1");
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EventRecord opened;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::SERIAL_OPENED, &opened), 1U);
    EXPECT_TRUE(opened.has_details);
    EXPECT_EQ(opened.rs485, rs485_on);
    EXPECT_EQ(rig.engine.serial_port(), "/dev/ttyS1");
    // Lost and opened again: noted again, with what this open read.
    const Rs485 off{.state = Rs485::State::OFF};
    rig.transport.report_rs485(off, "/dev/ttyS1");
    rig.transport.failed_sends(1);
    rig.run_until(2 * SECOND);
    EXPECT_EQ(taken(rig.engine, ChannelEvent::SERIAL_OPENED, &opened), 1U);
    EXPECT_EQ(opened.rs485, off);
}

TEST(EngineEvents, AStreamsConnectNotesNoSerialOpen) {
    Rig rig(channel_of(1, quick_failure(2, 10), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    EXPECT_EQ(taken(rig.engine, ChannelEvent::SERIAL_OPENED), 0U);
}

TEST(EngineEvents, EachRefusedConnectIsNoted) {
    Rig rig(channel_of(1, quick_failure(2, 3), TransportKind::TCP), 1);
    rig.transport.refuse_connects(3, 10 * MILLISECOND);
    rig.run_until(8 * SECOND);
    ASSERT_EQ(rig.state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(taken(rig.engine, ChannelEvent::REFUSED), 3U);
    EXPECT_EQ(taken(rig.engine, ChannelEvent::LOST), 0U);
}

// The lead's ruling on PR 188: every failed connect is logged, with its
// reason.
CloseReason failed_connect_reason(TransportKind transport,
                                  const std::function<void(Rig&)>& fault) {
    Rig rig(channel_of(1, quick_failure(2, 3), transport), 1);
    fault(rig);
    rig.run_until(5 * SECOND);
    EventRecord failed;
    EXPECT_GE(taken(rig.engine, ChannelEvent::REFUSED, &failed), 1U);
    return static_cast<CloseReason>(failed.reason);
}

TEST(EngineEvents, EachFailedConnectIsNotedWithItsReason) {
    EXPECT_EQ(failed_connect_reason(TransportKind::TCP,
                                    [](Rig& rig) {
                                        rig.transport.refuse_connects(
                                            1, 10 * MILLISECOND);
                                    }),
              CloseReason::REFUSED);
    EXPECT_EQ(failed_connect_reason(
                  TransportKind::TCP,
                  [](Rig& rig) { rig.transport.connect_delay(10 * SECOND); }),
              CloseReason::TIMED_OUT);
    EXPECT_EQ(
        failed_connect_reason(TransportKind::TCP,
                              [](Rig& rig) { rig.transport.fail_connects(1); }),
        CloseReason::UNREACHABLE);
    EXPECT_EQ(
        failed_connect_reason(TransportKind::SERIAL,
                              [](Rig& rig) { rig.transport.fail_connects(1); }),
        CloseReason::OPEN_FAILED);
    // A port the driver may not open: its own reason, which names the
    // install option (#106, r-3c). A stream is never denied.
    EXPECT_EQ(failed_connect_reason(TransportKind::SERIAL,
                                    [](Rig& rig) {
                                        rig.transport.fail_connects(1);
                                        rig.transport.deny_access(true);
                                    }),
              CloseReason::NO_ACCESS);
    EXPECT_EQ(failed_connect_reason(TransportKind::TCP,
                                    [](Rig& rig) {
                                        rig.transport.fail_connects(1);
                                        rig.transport.deny_access(true);
                                    }),
              CloseReason::UNREACHABLE);
}

TEST(EngineEvents, APartialFrameIsAnOwnCloseWithItsReason) {
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.partial_sends(1);
    rig.run_until(2 * SECOND);
    EventRecord closed;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::CLOSED, &closed), 1U);
    EXPECT_EQ(closed.reason, static_cast<std::uint8_t>(CloseReason::PARTIAL));
}

TEST(EngineEvents, AFailedSideEffectReadIsAnOwnCloseWithItsReason) {
    ReadRules rules{.max_units = LARGE};
    rules.ranges = {ReadRange{.kind = ReadRange::Kind::SIDE_EFFECT,
                              .unit_id = 1,
                              .first = 0,
                              .last = 0}};
    CompiledChannel side = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 1, SLOW)}}, rules);
    side.devices[0].failure = quick_failure(2, 3);
    Rig rig(std::move(side), 1);
    rig.bus.fault(1, Fault::SILENT);
    rig.run_until(500 * MILLISECOND);
    EventRecord closed;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::CLOSED, &closed), 1U);
    EXPECT_EQ(closed.reason,
              static_cast<std::uint8_t>(CloseReason::SIDE_EFFECT));
}

TEST(EngineEvents, AnOwnCloseNotResumedInTimeIsALossOfItsOwnReason) {
    // A partial send closes the connection; every reconnect is refused past
    // `connect_timeout` (3 s): the loss is "not resumed", not "peer".
    Rig rig(channel_of(1, quick_failure(0, 5), TransportKind::TCP), 1);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    rig.transport.partial_sends(1);
    rig.transport.refuse_connects(100, MILLISECOND);
    rig.run_until(10 * SECOND);
    EventRecord lost;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::LOST, &lost), 1U);
    EXPECT_EQ(lost.reason, static_cast<std::uint8_t>(CloseReason::NOT_RESUMED));
}

TEST(EngineEvents, AnOwnCloseIsNotedWithItsReason) {
    // A broken frame on tcp: closed by the driver, resumed, never lost.
    Rig rig(channel_of(2, quick_failure(2, 3), TransportKind::TCP), 2);
    rig.run_until(300 * MILLISECOND);
    rig.bus.fault(2, Fault::GARBAGE);
    rig.run_until(450 * MILLISECOND);
    rig.bus.fault(2, Fault::NONE);
    rig.run_until(700 * MILLISECOND);
    ASSERT_GE(rig.transport.abortive_closes(), 1);
    EventRecord closed;
    EXPECT_EQ(taken(rig.engine, ChannelEvent::CLOSED, &closed),
              static_cast<std::uint64_t>(rig.transport.abortive_closes()));
    EXPECT_EQ(closed.reason, static_cast<std::uint8_t>(CloseReason::BROKEN));
    EXPECT_EQ(taken(rig.engine, ChannelEvent::LOST), 0U);
}

TEST(EngineEvents, ARunOfTimeOutsIsAnOwnCloseAndALoss) {
    Rig rig(channel_of(2, quick_failure(0, 3), TransportKind::TCP), 2);
    rig.bus.fault(1, Fault::SILENT);
    rig.bus.fault(2, Fault::SILENT);
    rig.run_until(250 * MILLISECOND);
    ASSERT_GE(rig.engine.counts().own_closes, 1U);
    EventRecord closed;
    EventRecord lost;
    EXPECT_GE(taken(rig.engine, ChannelEvent::CLOSED, &closed), 1U);
    EXPECT_GE(taken(rig.engine, ChannelEvent::LOST, &lost), 1U);
    EXPECT_EQ(closed.reason, static_cast<std::uint8_t>(CloseReason::TIMEOUTS));
    EXPECT_EQ(lost.reason, static_cast<std::uint8_t>(CloseReason::TIMEOUTS));
}

TEST(EngineEvents, AbsentPointsAreNotedOncePerConnection) {
    Rig rig(channel_of(1, quick_failure(0, 1), TransportKind::TCP), 1);
    rig.bus.fault(1, Fault::ABSENT);
    rig.run_until(5 * FAST_PERIOD);
    EventRecord absent;
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::POINT_ABSENT, &absent), 1U);
    EXPECT_EQ(absent.check, 1U);  // the points of the answer
    rig.run_until(10 * FAST_PERIOD);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::POINT_ABSENT), 0U);
    // A new connection gives a new summary.
    rig.transport.close_by_peer();
    rig.run_until(10 * FAST_PERIOD + 3 * SECOND);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::POINT_ABSENT), 1U);
}

// --- A connection kept across a generation change (D-226) ---------------

// A stale answer on a kept connection: transaction id `transaction`, unit
// 1, OK, one unit, value 99.
std::vector<std::byte> stale_answer(std::uint32_t transaction) {
    constexpr unsigned BYTE_BITS = 8;
    constexpr std::uint32_t LOW = 0xFFU;
    return {
        std::byte{static_cast<std::uint8_t>((transaction >> BYTE_BITS) & LOW)},
        std::byte{static_cast<std::uint8_t>(transaction & LOW)},
        std::byte{1},
        std::byte{0},
        std::byte{0},
        std::byte{1},
        std::byte{0},
        std::byte{99}};
}

// Which request a stale answer names: the first new one (the test
// protocol carries the id on every framing, so that is the case a framing
// without one would meet), or the first of the earlier engine.
enum class Stale : std::uint8_t { NEXT_ID, FIRST_ID };

// The rig's engine reads the device (7) and is left idle at a boundary;
// `kept` is what its worker would keep. The device then holds 8.
void read_and_keep(Rig& rig, KeptState& kept) {
    rig.bus.set(1, 0, 0, 7);
    rig.run_until(FAST_PERIOD - MILLISECOND);
    ASSERT_TRUE(rig.engine.idle_connection());
    ASSERT_EQ(rig.tags.point(0, 0).value, 7);
    kept = KeptState{.connects = rig.engine.counts().connects,
                     .refused = rig.engine.counts().refused,
                     .channel_state = rig.engine.channel_state()};
    rig.bus.set(1, 0, 0, 8);
}

// Whether any point write from `from` on wrote the stale value 99.
bool wrote_stale(const RecordingTags& tags, std::size_t from) {
    const auto& history = tags.history();
    return std::any_of(history.begin() + static_cast<std::ptrdiff_t>(from),
                       history.end(), [](const RecordingTags::Logged& logged) {
                           return logged.written.value == 99;
                       });
}

// A new engine starts on the kept connection as the next generation's
// does, after a stale answer was queued `stale_after_ns` from its start: it
// must write the device's 8, never 99, on the one connection.
void expect_the_real_answer(TransportKind transport, Stale which,
                            std::int64_t stale_after_ns) {
    Rig rig(channel_of(1, quick_failure(2, 10), transport), 1);
    KeptState kept;
    read_and_keep(rig, kept);
    ChannelState next = kept.channel_state;
    const std::uint32_t transaction =
        which == Stale::NEXT_ID ? next.take_transaction_id() : 0;
    const std::int64_t start = rig.clock.monotonic_ns();
    rig.transport.inject(stale_answer(transaction), start + stale_after_ns);
    const std::size_t before = rig.tags.history().size();
    ChannelEngine engine(rig.channel, rig.protocol, rig.transport, rig.clock,
                         rig.tags);
    ASSERT_TRUE(engine.start_connected(kept));
    (void)run_engine(engine, rig.clock, start + 50 * MILLISECOND);
    EXPECT_GT(rig.tags.history().size(), before);
    EXPECT_FALSE(wrote_stale(rig.tags, before));
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.point(0, 0).value, 8);
    EXPECT_EQ(rig.transport.connects(), 1);
}

// The committee's B1: serial frames over a stream carry no transaction id,
// so an answer that came during the detach would be taken for the first
// request's. It is dropped before the first send, on every transport; the
// stale frame carries the id of that first request, as a frame without an
// id matches it.
TEST(KeptConnection, StaleInputIsDroppedBeforeTheFirstSendOverRtuOverTcp) {
    expect_the_real_answer(TransportKind::RTU_OVER_TCP, Stale::NEXT_ID, 0);
}

TEST(KeptConnection, StaleInputIsDroppedBeforeTheFirstSendOnASerialLine) {
    expect_the_real_answer(TransportKind::SERIAL, Stale::NEXT_ID, 0);
}

TEST(KeptConnection, StaleInputIsDroppedBeforeTheFirstSendOverTcp) {
    expect_the_real_answer(TransportKind::TCP, Stale::NEXT_ID, 0);
}

// The committee's S1: on `tcp` the transaction counter goes on from the
// earlier engine's, so a late answer to an earlier request (id 0), arriving
// after the drain and before the answer, is a stale frame, not an answer.
// The lead's rulings on the quiet time (D-229): a kept connection with
// serial frames, on a line or over a stream, follows the rule of the send
// after a bad frame. A device still sending at the start (or a late answer
// a gateway forwards) is not talked over: the first request waits until
// the line has been quiet for its quiet time.
void expect_quiet_before_the_first_send(TransportKind transport) {
    CompiledChannel channel = channel_of(1, quick_failure(2, 10), transport);
    channel.line = LineTiming{.bit_rate = 9600,
                              .bits_per_char = bits_per_char(8, true, 1)};
    Rig rig(std::move(channel), 1);
    KeptState kept;
    read_and_keep(rig, kept);
    const std::int64_t start = rig.clock.monotonic_ns();
    const std::int64_t noisy_until = start + 20 * MILLISECOND;
    rig.transport.noise(start, noisy_until);
    const std::size_t sent = rig.bus.log().size();
    ChannelEngine engine(rig.channel, rig.protocol, rig.transport, rig.clock,
                         rig.tags);
    ASSERT_TRUE(engine.start_connected(kept));
    (void)run_engine(engine, rig.clock, start + 200 * MILLISECOND);
    ASSERT_GT(rig.bus.log().size(), sent);
    EXPECT_GE(rig.bus.log()[sent].time_ns,
              noisy_until + quiet_time_ns(rig.channel.line) - MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).value, 8);
}

TEST(KeptConnection, AKeptSerialLineWaitsForQuietBeforeTheFirstSend) {
    expect_quiet_before_the_first_send(TransportKind::SERIAL);
}

TEST(KeptConnection, AKeptRtuOverTcpWaitsForQuietBeforeTheFirstSend) {
    expect_quiet_before_the_first_send(TransportKind::RTU_OVER_TCP);
}

TEST(KeptConnection, TheTransactionCounterGoesOnOverTcp) {
    expect_the_real_answer(TransportKind::TCP, Stale::FIRST_ID, LATENCY / 2);
}

// --- D-238: a device's decoded-text bound (DI 5.1) -------------------------

// One device: STRING p0 of two units ("abcd"), STRING p1 ("ef"), a number
// p2 (7) and STRING p3 ("gh"), in one request.
CompiledChannel text_bound_channel(std::uint8_t second) {
    const std::uint32_t after = 2U + second;
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {{.first = 0, .count = 2, .group = FAST},
                                  {.first = 2, .count = second, .group = FAST},
                                  {.first = after, .group = FAST},
                                  {.first = after + 1, .group = FAST}}}},
                     ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure = quick_failure(0, 3);
    for (const std::size_t point : {0U, 1U, 3U}) {
        PointRules& rules = channel.devices[0].points[point].rules;
        rules.tag_type = tag::TagType::STRING;
        rules.raw_kind = RawKind::STRING;
    }
    return channel;
}

// The device's caps, with `bound` its decoded-text bound.
std::vector<DeviceCaps> text_bound_caps(const CompiledChannel& channel,
                                        std::size_t bound) {
    const TestProtocol protocol;
    std::vector<DeviceCaps> caps{protocol.device_caps(channel.devices[0])};
    caps.back().max_decoded_text_bytes = bound;
    return caps;
}

// NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test rig whose parts are its interface
struct TextBoundRig {
    // `second`: the registers of the second STRING point, "ef" then "xy".
    explicit TextBoundRig(std::size_t bound, std::uint8_t second = 1)
        : channel(text_bound_channel(second)),
          bus(bus_of_units(1)),
          transport(bus, clock, LATENCY),
          caps(text_bound_caps(channel, bound)),
          engine(channel, protocol, transport, clock, tags,
                 std::span<const DeviceCaps>(caps)) {
        bus.set(1, 0, 0, 0x6162);  // "ab"
        bus.set(1, 0, 1, 0x6364);  // "cd"
        bus.set(1, 0, 2, 0x6566);  // "ef"
        if (second > 1) {
            bus.set(1, 0, 3, 0x7879);  // "xy"
        }
        bus.set(1, 0, 2U + second, 7);
        bus.set(1, 0, 3U + second, 0x6768);  // "gh"
    }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    std::vector<DeviceCaps> caps;
    ChannelEngine engine;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// Point `point` of the rig's device was written BAD with OUT_OF_RANGE.
bool out_of_range(const TextBoundRig& rig, std::uint32_t point) {
    return rig.tags.point(0, point).quality == tag::Quality::BAD &&
           rig.tags.has_flag(0, point, Flag::OUT_OF_RANGE);
}

// In order: "abcd" takes 4 of 5 bytes, "ef" would pass the bound, so it and
// the later STRING "gh" are BAD with OUT_OF_RANGE and counted, in
// `invalid` as well; the number
// between them is written as usual, and nothing is a broken answer.
TEST(EngineTextBound,
     TheSampleOverTheBoundAndLaterStringsAreBadTheRestWritten) {
    TextBoundRig rig(5);
    ASSERT_TRUE(rig.engine.status().ok());
    (void)run_engine(rig.engine, rig.clock, 300 * MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_TRUE(out_of_range(rig, 1));
    EXPECT_TRUE(rig.tags.point(0, 2).quality == tag::Quality::GOOD &&
                rig.tags.point(0, 2).value == 7);
    EXPECT_TRUE(out_of_range(rig, 3));
    EXPECT_EQ(rig.engine.counts().broken, 0U);
    const std::uint64_t counted = rig.engine.device_counts(0).text_over_bound;
    EXPECT_TRUE(counted >= 2 && counted % 2 == 0) << counted;  // two an answer
    // A DEVICE_INVALID sample: in sys.dev.<device>.invalid too (11.1).
    EXPECT_EQ(rig.engine.device_counts(0).invalid, counted);
}

// Every STRING VALUE sample after the one past the bound is BAD, even one
// that would fit by itself: "abcd" takes 4 of 6 bytes, "efxy" would pass,
// and "gh" alone (4 + 2) would not; it is BAD with OUT_OF_RANGE all the
// same (the C++ review of PR 295).
TEST(EngineTextBound, AStringAfterTheBoundIsBadEvenIfItWouldFitAlone) {
    TextBoundRig rig(6, 2);
    ASSERT_TRUE(rig.engine.status().ok());
    (void)run_engine(rig.engine, rig.clock, 300 * MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_TRUE(out_of_range(rig, 1));
    EXPECT_TRUE(rig.tags.point(0, 2).quality == tag::Quality::GOOD &&
                rig.tags.point(0, 2).value == 7);
    EXPECT_TRUE(out_of_range(rig, 3));
}

// The record is noted once for the device, with the bound, however many
// answers pass it; the count goes on.
TEST(EngineTextBound, TheRecordIsNotedOnceWithTheBound) {
    TextBoundRig rig(5);
    (void)run_engine(rig.engine, rig.clock, 300 * MILLISECOND);
    const std::uint64_t counted = rig.engine.device_counts(0).text_over_bound;
    EventRecord record;
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::TEXT_OVER_BOUND, &record), 1U);
    EXPECT_EQ(record.check, 5U);
    (void)run_engine(rig.engine, rig.clock, 2 * SECOND);
    EXPECT_GT(rig.engine.device_counts(0).text_over_bound, counted);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::TEXT_OVER_BOUND), 0U);
}

// Within the bound, every string is written GOOD and nothing is counted
// (a bound of 8 holds the 8 bytes here).
TEST(EngineTextBound, StringsWithinTheBoundAreWritten) {
    TextBoundRig rig(8);
    (void)run_engine(rig.engine, rig.clock, 300 * MILLISECOND);
    for (const std::uint32_t point : {0U, 1U, 3U}) {
        EXPECT_EQ(rig.tags.point(0, point).quality, tag::Quality::GOOD)
            << point;
    }
    EXPECT_EQ(rig.engine.device_counts(0).text_over_bound, 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::TEXT_OVER_BOUND), 0U);
}

// `configure` refuses a decoded-text bound over 1 MiB (DI 5.1): the engine
// is not built; 1 MiB itself is allowed.
TEST(EngineTextBound, ABoundOverOneMebibyteIsRefused) {
    EXPECT_FALSE(TextBoundRig(MAX_DECODED_TEXT_BYTES + 1).engine.status().ok());
    EXPECT_TRUE(TextBoundRig(MAX_DECODED_TEXT_BYTES).engine.status().ok());
}

// --- The decode text buffer (DI 2.2, 5.1) ---------------------------------

TEST(SampleSinkText, TheBufferGivesItsFreeRestAndMarksItUsed) {
    std::array<DeliveredSample, 2> storage{};
    std::array<std::byte, 8> text{};
    SampleSink sink(storage, text);
    EXPECT_EQ(sink.text_buffer().size(), 8U);
    sink.text_buffer()[0] = std::byte{'a'};
    sink.text_used(3);
    // The next text starts after the used part: nothing is moved.
    EXPECT_EQ(sink.text_buffer().data(), text.data() + 3);
    EXPECT_EQ(sink.text_buffer().size(), 5U);
    EXPECT_EQ(sink.used_text().size(), 3U);
    EXPECT_EQ(sink.text_faults(), 0U);
}

TEST(SampleSinkText, AUseOfMoreThanTheFreePartIsClampedAndCounted) {
    std::array<DeliveredSample, 2> storage{};
    std::array<std::byte, 8> text{};
    SampleSink sink(storage, text);
    sink.text_used(2);
    sink.text_used(7);  // 6 are free
    EXPECT_EQ(sink.used_text().size(), 8U);
    EXPECT_TRUE(sink.text_buffer().empty());
    EXPECT_EQ(sink.text_faults(), 1U);
    EXPECT_EQ(sink.text_fault_at(), 2U);
}

TEST(SampleSinkText, ClearResetsTheUsedCountAndKeepsTheBytes) {
    std::array<DeliveredSample, 2> storage{};
    std::array<std::byte, 4> text{};
    SampleSink sink(storage, text);
    sink.text_buffer()[0] = std::byte{'z'};
    sink.text_used(5);
    sink.clear();
    EXPECT_EQ(sink.text_buffer().size(), 4U);
    EXPECT_EQ(sink.text_faults(), 0U);
    EXPECT_EQ(text[0], std::byte{'z'});
}

TEST(SampleSinkText, ASinkWithoutABufferHasNoRoom) {
    std::array<DeliveredSample, 2> storage{};
    SampleSink sink(storage);
    EXPECT_TRUE(sink.text_buffer().empty());
    sink.text_used(1);
    EXPECT_EQ(sink.text_faults(), 1U);
}

// The test protocol's binding of point `point` of device `device`.
TestPoint& test_point(CompiledChannel& channel, std::size_t device,
                      std::size_t point) {
    return dynamic_cast<TestPoint&>(
        *channel.devices.at(device).points.at(point).protocol);
}

// Device `device` declares decoded-text bound `bound` (2.8).
void declare_text_bound(CompiledChannel& channel, std::size_t device,
                        std::size_t bound) {
    dynamic_cast<TestDevice&>(*channel.devices.at(device).protocol).text_bound =
        bound;
}

// The test protocol's largest answer (2.8).
constexpr std::size_t TEST_FRAME = ANSWER_HEADER_BYTES + (2 * MAX_UNITS);

// One device per entry of `forms`, unit 1 on: a STRING point of two units
// ("A", 0xE9, "b", 0xFC: "Aébü" in Latin-1) in that text form.
CompiledChannel latin1_channel(std::initializer_list<TextForm> forms) {
    std::vector<DeviceSpec> devices;
    std::uint8_t unit = 1;
    for (std::size_t index = 0; index < forms.size(); ++index, ++unit) {
        devices.push_back(
            {.name = "d" + std::to_string(unit),
             .unit_id = unit,
             .points = {{.first = 0, .count = 2, .group = FAST}}});
    }
    CompiledChannel channel =
        make_channel(devices, ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    std::size_t device = 0;
    for (const TextForm form : forms) {
        CompiledPoint& point = channel.devices[device].points[0];
        point.rules.tag_type = tag::TagType::STRING;
        point.rules.raw_kind = RawKind::STRING;
        test_point(channel, device, 0).text = form;
        declare_text_bound(channel, device, 2 * TEST_FRAME);
        ++device;
    }
    return channel;
}

void set_latin1(SimBus& bus, std::uint8_t units) {
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        bus.set(unit, 0, 0, 0x41E9);  // "A", e acute
        bus.set(unit, 0, 1, 0x62FC);  // "b", u diaeresis
    }
}

// The text, converted to UTF-8 in the channel's buffer, is written; the
// buffer is the declared bound, and no chain holds a string.
TEST(EngineTextBuffer, ConvertedTextIsWrittenFromTheBuffer) {
    Rig rig(latin1_channel({TextForm::LATIN1}), 1);
    ASSERT_TRUE(rig.engine.status().ok());
    EXPECT_EQ(rig.engine.text_buffer_bytes(), 2 * TEST_FRAME);
    EXPECT_EQ(rig.engine.chain_text_bytes(0), 0U);
    set_latin1(rig.bus, 1);
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.text(0, 0),
              "A\xC3\xA9"
              "b\xC3\xBC");
}

// A channel whose devices keep the default bound has an empty buffer.
TEST(EngineTextBuffer, TheDefaultBoundsGiveAnEmptyBuffer) {
    CompiledChannel channel = latin1_channel({TextForm::FRAME});
    declare_text_bound(channel, 0, 0);
    const Rig rig(std::move(channel), 1);
    EXPECT_EQ(rig.engine.text_buffer_bytes(), 0U);
}

// `text_used` past the free part: clamped and counted, the sample BAD with
// OUT_OF_RANGE and counted as invalid; nothing past the buffer is read.
TEST(EngineTextBuffer, AUsePastTheFreePartMakesTheSampleBad) {
    Rig rig(latin1_channel({TextForm::PAST_FREE}), 1);
    set_latin1(rig.bus, 1);
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::OUT_OF_RANGE));
    EXPECT_GE(rig.engine.device_counts(0).text_faults, 1U);
    EXPECT_EQ(rig.engine.device_counts(0).invalid,
              rig.engine.device_counts(0).text_faults);
}

// A sample pointing outside its frame and the buffer's used part (the
// protocol's own memory) is BAD with OUT_OF_RANGE and counted as invalid.
TEST(EngineTextBuffer, ASampleOutsideTheFrameAndTheBufferIsBad) {
    Rig rig(latin1_channel({TextForm::OUTSIDE}), 1);
    set_latin1(rig.bus, 1);
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::OUT_OF_RANGE));
    EXPECT_GE(rig.engine.device_counts(0).invalid, 1U);
    EXPECT_EQ(rig.engine.device_counts(0).text_faults, 0U);
}

// A text that starts in its frame, or in the buffer's used part, but runs
// past its end is outside both: BAD with OUT_OF_RANGE, never read (5.1;
// the C++ review of PR 322).
TEST(EngineTextBuffer, ATextRunningPastTheFrameOrTheUsedPartIsBad) {
    for (const TextForm form : {TextForm::PAST_FRAME, TextForm::PAST_USED}) {
        Rig rig(latin1_channel({form}), 1);
        set_latin1(rig.bus, 1);
        rig.run_until(3 * LATENCY);
        EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD)
            << static_cast<int>(form);
        EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::OUT_OF_RANGE))
            << static_cast<int>(form);
        EXPECT_GE(rig.engine.device_counts(0).invalid, 1U)
            << static_cast<int>(form);
    }
}

// The buffer is the largest bound above its device's frame, and each
// device is held to its own bound: d1's bound of 4 bytes (below its frame)
// does not size the buffer and refuses its 6 bytes of text; d2, of twice
// the frame, writes the same text.
TEST(EngineTextBuffer, EachDeviceIsHeldToItsOwnBound) {
    CompiledChannel channel =
        latin1_channel({TextForm::LATIN1, TextForm::LATIN1});
    declare_text_bound(channel, 0, 4);
    Rig rig(std::move(channel), 2);
    EXPECT_EQ(rig.engine.text_buffer_bytes(), 2 * TEST_FRAME);
    set_latin1(rig.bus, 2);
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, Flag::OUT_OF_RANGE));
    EXPECT_GE(rig.engine.device_counts(0).text_over_bound, 1U);
    EXPECT_EQ(rig.tags.point(1, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.text(1, 0),
              "A\xC3\xA9"
              "b\xC3\xBC");
}

// --- Text in a chain (DI 5.5, #302) --------------------------------------

// A chain of two STRING points: p0 ("abcd", units 0 and 1) names p1
// ("wxyz", units 10 and 11) as its companion, and 4 units a request put
// them in two requests, the first of them chained.
CompiledChannel chained_strings() {
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {{.first = 0, .count = 2, .group = FAST, .companions = {1}},
                     {.first = 10, .count = 2, .group = FAST}}}},
        ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    for (CompiledPoint& point : channel.devices[0].points) {
        point.rules.tag_type = tag::TagType::STRING;
        point.rules.raw_kind = RawKind::STRING;
    }
    return channel;
}

void set_chained_strings(SimBus& bus) {
    bus.set(1, 0, 0, 0x6162);   // "ab"
    bus.set(1, 0, 1, 0x6364);   // "cd"
    bus.set(1, 0, 10, 0x7778);  // "wx"
    bus.set(1, 0, 11, 0x797A);  // "yz"
}

// The chain is published when its last answer is in; the held STRING point
// keeps its own text, not the bytes of the later answer that took the
// receive buffer (#302).
TEST(EngineChainText, AStringPointInAChainKeepsItsOwnText) {
    CompiledChannel channel = chained_strings();
    const ReadPlan& plan = channel.devices[0].plan;
    ASSERT_EQ(plan.requests.size(), 2U);
    ASSERT_TRUE(plan.requests[0].chained);
    ASSERT_FALSE(plan.requests[1].chained);
    Rig rig(std::move(channel), 1);
    set_chained_strings(rig.bus);
    rig.run_until(3 * LATENCY);
    ASSERT_EQ(rig.tags.point(0, 0).writes, 1);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.tags.text(0, 0), "abcd");
    EXPECT_EQ(rig.tags.text(0, 1), "wxyz");
    EXPECT_EQ(rig.engine.counts().chain_overflows, 0U);
}

// The room is the device's bound once per request of its longest chain
// holding a string: two requests of the test protocol's frame.
TEST(EngineChainText, TheRoomIsTheBoundPerRequestOfTheChain) {
    const Rig rig(chained_strings(), 1);
    EXPECT_EQ(rig.engine.chain_text_bytes(0), 2 * TEST_FRAME);
    EXPECT_EQ(rig.engine.text_buffer_bytes(), 0U);
}

// Text converted into the buffer is copied too: the buffer is reused by
// the chain's next answer.
TEST(EngineChainText, ConvertedTextInAChainKeepsItsOwnText) {
    CompiledChannel channel = chained_strings();
    test_point(channel, 0, 0).text = TextForm::LATIN1;
    test_point(channel, 0, 1).text = TextForm::LATIN1;
    declare_text_bound(channel, 0, 2 * TEST_FRAME);
    Rig rig(std::move(channel), 1);
    set_chained_strings(rig.bus);
    rig.bus.set(1, 0, 0, 0x41E9);  // "A", e acute
    rig.run_until(3 * LATENCY);
    EXPECT_EQ(rig.tags.text(0, 0),
              "A\xC3\xA9"
              "cd");
    EXPECT_EQ(rig.tags.text(0, 1), "wxyz");
}

// The room is emptied when a chain is published: 3,000 chains of "abcd"
// in a room of 268 bytes, which would fill after 67 if it were not, are
// all published, none an overflow (the C++ review of PR 322).
TEST(EngineChainText, TheRoomIsEmptiedAfterEachChain) {
    constexpr int CHAINS = 3'000;
    Rig rig(chained_strings(), 1);
    set_chained_strings(rig.bus);
    rig.run_until((CHAINS + 1) * FAST_PERIOD);
    EXPECT_GE(rig.tags.point(0, 0).writes, CHAINS);
    EXPECT_EQ(rig.engine.counts().chain_overflows, 0U);
    EXPECT_EQ(rig.tags.text(0, 0), "abcd");
}

// A held string that does not fit the room makes the chain overflow: none
// of it is published, and the overflow is counted (P9). A bound of 1 byte
// gives a room of 2; "abcd" takes 4.
TEST(EngineChainText, AStringThatDoesNotFitTheRoomOverflowsTheChain) {
    CompiledChannel channel = chained_strings();
    declare_text_bound(channel, 0, 1);
    Rig rig(std::move(channel), 1);
    ASSERT_EQ(rig.engine.chain_text_bytes(0), 2U);
    set_chained_strings(rig.bus);
    rig.run_until(3 * LATENCY);
    EXPECT_GE(rig.engine.counts().chain_overflows, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::BAD);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, Flag::OUT_OF_RANGE));
}

// --- A sample of another kind than the raw type (5.1, D-376) ---------------

// Two devices of two unsigned points each; the protocol sends point 0 of
// each as a signed value, a protocol fault.
CompiledChannel sample_kind_channel() {
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, FAST)},
         {.name = "d2", .unit_id = 2, .points = adjacent(0, 2, FAST)}},
        ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    for (std::size_t device = 0; device < 2; ++device) {
        test_point(channel, device, 0).sent_kind = RawKind::SIGNED;
    }
    return channel;
}

// Registers 0 and 1 of both units hold 5 and 6.
void set_sample_kind_registers(Rig& rig) {
    for (std::uint8_t unit = 1; unit <= 2; ++unit) {
        rig.bus.set(unit, 0, 0, 5);
        rig.bus.set(unit, 0, 1, 6);
    }
}

// The sample of another kind is BAD with OUT_OF_RANGE, never converted, and
// counted in `sample_kind` and in `invalid` (11.1); the point of the right
// kind beside it is written as usual, and the answer is not broken.
::testing::AssertionResult refused_and_counted(Rig& rig, std::uint32_t device) {
    const RecordingTags::Written wrong = rig.tags.point(device, 0);
    const RecordingTags::Written right = rig.tags.point(device, 1);
    const DeviceCounts counted = rig.engine.device_counts(device);
    const bool refused =
        wrong.quality == tag::Quality::BAD &&
        rig.tags.has_flag(device, 0, Flag::OUT_OF_RANGE) && wrong.value != 5 &&
        right.quality == tag::Quality::GOOD && right.value == 6 &&
        counted.sample_kind >= 1 && counted.invalid == counted.sample_kind;
    if (refused) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "device " << device << ": sample_kind " << counted.sample_kind
           << ", invalid " << counted.invalid;
}

// The device's SAMPLE_KIND event: one, naming point 0 and a SIGNED sample.
::testing::AssertionResult noted_once(ChannelEngine& engine,
                                      std::uint32_t device) {
    EventRecord record;
    const std::uint64_t count =
        taken(engine, device, DeviceEvent::SAMPLE_KIND, &record);
    if (count == 1 && record.check == 0 &&
        record.reason == static_cast<std::uint8_t>(RawKind::SIGNED)) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "device " << device << ": count " << count << ", point "
           << record.check << ", kind " << int{record.reason};
}

TEST(EngineSampleKind, ASampleOfAnotherKindIsBadAndCountedInInvalid) {
    Rig rig(sample_kind_channel(), 2);
    set_sample_kind_registers(rig);
    ASSERT_TRUE(rig.engine.status().ok());
    rig.run_until(300 * MILLISECOND);
    EXPECT_TRUE(refused_and_counted(rig, 0));
    EXPECT_TRUE(refused_and_counted(rig, 1));
    EXPECT_EQ(rig.engine.counts().broken, 0U);
}

// The record is noted once per device, the first time, with the point and
// the sample's kind, however many samples follow; the count goes on.
TEST(EngineSampleKind, TheRecordIsNotedOncePerDevice) {
    Rig rig(sample_kind_channel(), 2);
    set_sample_kind_registers(rig);
    rig.run_until(300 * MILLISECOND);
    EXPECT_TRUE(noted_once(rig.engine, 0));
    EXPECT_TRUE(noted_once(rig.engine, 1));
    const std::uint64_t counted = rig.engine.device_counts(0).sample_kind;
    rig.run_until(2 * SECOND);
    EXPECT_GT(rig.engine.device_counts(0).sample_kind, counted);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::SAMPLE_KIND), 0U);
    EXPECT_EQ(taken(rig.engine, 1, DeviceEvent::SAMPLE_KIND), 0U);
}

// Samples of the raw type note and count nothing.
TEST(EngineSampleKind, SamplesOfTheRawTypeNoteNothing) {
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = adjacent(0, 2, FAST)}},
        ReadRules{.max_units = LARGE});
    channel.transport = TransportKind::TCP;
    Rig rig(std::move(channel), 1);
    rig.bus.set(1, 0, 0, 5);
    rig.run_until(300 * MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
    EXPECT_EQ(rig.engine.device_counts(0).sample_kind, 0U);
    EXPECT_EQ(rig.engine.device_counts(0).invalid, 0U);
    EXPECT_EQ(taken(rig.engine, 0, DeviceEvent::SAMPLE_KIND), 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
