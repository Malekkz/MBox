// The channel engine's order path over the loopback (driver interface
// contract 6.6, 7.3, 8.3 to 8.9; decision D-180; conformance tests 23, 24,
// 25, 41): an output's list of writes sent once each, in order and
// exclusively; the refusal at execution; the expiry; the claim; each end of
// a step; the connection after a write; orders across a reconnect.

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/timing.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint32_t TARGET = 50;  // the output's register

using WriteAnswer = SimBus::WriteAnswer;

// The worker's side, recorded: every claim and end in order, the epochs it
// gives, and whether a claim succeeds. A ticket is claimed once at most, as
// the link's claim cell allows (D-181): a second claim fails (the review of
// PR 210). `on_end` runs at each end, before it is recorded.
class Host final : public OrderHost {
public:
    std::map<std::uint32_t, std::uint64_t> epochs;
    std::vector<std::uint64_t> claims;
    std::vector<OrderEnd> ends;
    // Every claim (true) and end (false), with its ticket, in order.
    std::vector<std::pair<bool, std::uint64_t>> events;
    std::function<void(const OrderEnd&)> on_end;
    bool grant = true;
    bool authority = true;
    bool local_after_ask = false;
    std::vector<std::uint32_t> authority_asked;

    // Every ticket claimed at most once, ended at most once, and claimed
    // before it was ended.
    void expect_once_each() const {
        std::map<std::uint64_t, int> claimed;
        std::map<std::uint64_t, int> ended;
        for (const auto& [claim, ticket] : events) {
            if (claim) {
                ++claimed[ticket];
            } else {
                EXPECT_EQ(claimed[ticket], 1) << "ended unclaimed " << ticket;
                ++ended[ticket];
            }
        }
        expect_once(claimed, "claimed again ");
        expect_once(ended, "ended again ");
    }
    static void expect_once(const std::map<std::uint64_t, int>& counts,
                            const char* what) {
        for (const auto& [ticket, count] : counts) {
            EXPECT_EQ(count, 1) << what << ticket;
        }
    }

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override {
        const auto found = epochs.find(device);
        return found == epochs.end() ? 0 : found->second;
    }
    // Check 6 at an AUTO order's first byte (R-21): what the panel allows
    // now, and each check asked, by output.
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t output) noexcept override {
        authority_asked.push_back(output);
        const bool allowed = authority;
        if (local_after_ask) {
            authority = false;  // the panel goes local right after
        }
        return allowed;
    }
    SCADA_RT bool claim(std::uint64_t ticket) noexcept override {
        const bool again =
            std::find(claims.begin(), claims.end(), ticket) != claims.end();
        claims.push_back(ticket);
        events.emplace_back(true, ticket);
        return grant && !again;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        if (on_end) {
            on_end(end);
        }
        events.emplace_back(false, end.ticket);
        ends.push_back(end);
    }
};

// A list of `steps` writes from register TARGET of unit `unit`, the first
// carrying the order's value and the others fixed values 0xA0 + index.
WriteList list_of_writes(std::uint8_t unit, std::uint8_t steps) {
    WriteList list;
    list.size = steps;
    for (std::uint8_t index = 0; index < steps; ++index) {
        WriteStep& step = *std::next(list.steps.begin(), index);
        step.unit_id = unit;
        step.first = TARGET + index;
        step.count = 1;
        if (index > 0) {
            step.carries = WriteStep::Carries::FIXED;
            step.pattern = 0xA0U + index;
            step.width = 16;
        }
    }
    return list;
}

// `units` devices of one point each on TCP (unit ids 1 to `units`), each
// with one setpoint output whose value list has `steps` writes.
CompiledChannel channel_with_outputs(std::uint8_t units, std::uint8_t steps,
                                     TransportKind transport,
                                     std::int64_t write_interval_ns,
                                     std::uint32_t group) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, group)});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 64});
    channel.transport = transport;
    channel.connection.reconnect_min_ns = SECOND;
    channel.connection.reconnect_max_ns = 8 * SECOND;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        CompiledDevice& device = channel.devices[unit - 1U];
        device.pacing.min_write_interval_ns = write_interval_ns;
        device.failure = FailureRules{.timeout_ns = 100 * MILLISECOND,
                                      .write_timeout_ns = 100 * MILLISECOND,
                                      .retries = 2,
                                      .demote_after = 3,
                                      .backoff_ns = SECOND,
                                      .backoff_max_ns = 4 * SECOND};
        device.outputs.push_back(
            CompiledOutput{.name = "d" + std::to_string(unit) + ".out",
                           .point = 0,
                           .kind = OutputKind::SETPOINT,
                           .value = list_of_writes(unit, steps)});
    }
    return channel;
}

SimBus bus_of(std::uint8_t units) {
    SimBus bus;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        bus.map(unit, 0, 0, 199);
    }
    return bus;
}

struct Rig {
    explicit Rig(std::uint8_t steps = 1, std::uint8_t units = 1,
                 TransportKind kind = TransportKind::TCP,
                 std::int64_t write_interval_ns = 0, std::uint32_t group = 0)
        : channel(channel_with_outputs(units, steps, kind, write_interval_ns,
                                       group)),
          bus(bus_of(units)),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, tags) {
        engine.set_order_host(host);
    }
    // A rig on a channel the test built itself.
    explicit Rig(CompiledChannel given)
        : channel(std::move(given)),
          bus(bus_of(static_cast<std::uint8_t>(channel.devices.size()))),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, tags) {
        engine.set_order_host(host);
    }
    ~Rig() { host.expect_once_each(); }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    Rig(Rig&&) = delete;
    Rig& operator=(Rig&&) = delete;

    // Runs until every device is RUNNING (its first poll answered).
    void start() {
        run_until(SECOND);
        for (std::uint32_t device = 0; device < channel.devices.size();
             ++device) {
            ASSERT_EQ(engine.failures().state(device), DeviceStatus::RUNNING);
        }
    }
    void run_until(std::int64_t end_ns) {
        (void)run_engine(engine, clock, end_ns);
    }
    // An order to device `device`'s output, its value `value`, expiring
    // `life_ns` from now.
    [[nodiscard]] EngineOrder order(std::uint64_t ticket,
                                    std::uint32_t device = 0,
                                    std::uint64_t value = 0x1234,
                                    std::int64_t life_ns = 10 * SECOND) const {
        return EngineOrder{.ticket = ticket,
                           .expiry_ns = clock.monotonic_ns() + life_ns,
                           .epoch = host.epoch(device),
                           .pattern = value,
                           .device = device,
                           .width = 16};
    }
    [[nodiscard]] std::vector<LoggedRequest> writes() const {
        std::vector<LoggedRequest> out;
        for (const LoggedRequest& request : bus.log()) {
            if (request.write) {
                out.push_back(request);
            }
        }
        return out;
    }
    [[nodiscard]] const OrderEnd& end() const { return host.ends.back(); }
    // Runs a millisecond at a time until `count` writes reached the bus,
    // up to `limit_ns`; true when they did.
    bool run_until_writes(std::size_t count, std::int64_t limit_ns) {
        while (writes().size() < count && clock.monotonic_ns() < limit_ns) {
            run_until(clock.monotonic_ns() + MILLISECOND);
        }
        return writes().size() >= count;
    }

    CompiledChannel channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    Host host;
    ChannelEngine engine;
};

// The registers of the three requests from the first write after `from`
// in the bus's log; a read is given as 0.
std::vector<std::uint32_t> three_from_first_write(const SimBus& bus,
                                                  std::size_t from) {
    std::vector<std::uint32_t> firsts;
    const auto log = std::span(bus.log()).subspan(from);
    auto write = std::find_if(
        log.begin(), log.end(),
        [](const LoggedRequest& request) { return request.write; });
    for (; write != log.end() && firsts.size() < 3; ++write) {
        firsts.push_back(write->write ? write->first : 0);
    }
    return firsts;
}

// Steps `engine` a millisecond at a time until `done` holds, up to
// `limit_ns`; true when it does.
template <class Done>
bool step_until(ChannelEngine& engine, SimClock& clock, std::int64_t limit_ns,
                Done done) {
    while (!done() && clock.monotonic_ns() < limit_ns) {
        (void)run_engine(engine, clock, clock.monotonic_ns() + MILLISECOND);
    }
    return done();
}

Answer of(std::uint8_t status, Reason reason, std::uint32_t raw = 0) {
    return Answer{.status = status, .reason = reason, .raw = raw};
}

// --- One write, its value, sent once -------------------------------------

// The lead's follow-up on PR 280 (D-229): an order cannot be the first
// send of an engine started on a kept connection. Its devices start again
// as after a connect, INITIALISING until a read answers, and the engine
// refuses an order to an INITIALISING device with nothing sent (the
// failure tracker; check 8 would let a CONNECTING one through). The first send
// is a read, which drops what arrived (D-226); the drop before an order's
// first step (`send_step`) is kept as a guard, no path reaches it first.
TEST(KeptConnection, AnOrderIsNeverTheFirstSendOfAKeptEngine) {
    Rig rig;
    rig.start();
    ASSERT_TRUE(rig.engine.idle_connection());
    const KeptState kept{.connects = rig.engine.counts().connects,
                         .refused = rig.engine.counts().refused,
                         .channel_state = rig.engine.channel_state()};
    const std::size_t requests = rig.bus.log().size();
    ChannelEngine engine(rig.channel, rig.protocol, rig.transport, rig.clock,
                         rig.tags);
    engine.set_order_host(rig.host);
    ASSERT_TRUE(engine.start_connected(kept));
    ASSERT_NE(engine.failures().state(0), DeviceStatus::RUNNING);
    engine.add_order(rig.order(7, 0, 0x1234));
    (void)run_engine(engine, rig.clock, rig.clock.monotonic_ns() + SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_TRUE(rig.writes().empty());
    ASSERT_GT(rig.bus.log().size(), requests);
    EXPECT_FALSE(rig.bus.log()[requests].write);
}

TEST(EngineOrders, ASetpointIsWrittenOnceWithTheOrdersValue) {
    Rig rig;
    rig.start();
    rig.engine.add_order(rig.order(7, 0, 0x1234));
    EXPECT_EQ(rig.engine.orders(), 1U);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().ticket, 7U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.end().first_sent_ns, rig.end().last_sent_ns);
    EXPECT_EQ(rig.host.claims, (std::vector<std::uint64_t>{7}));
    ASSERT_EQ(rig.writes().size(), 1U);
    EXPECT_EQ(rig.writes()[0].first, TARGET);
    EXPECT_EQ(rig.writes()[0].value, 0x1234U);
    EXPECT_EQ(rig.bus.value(1, 0, TARGET), 0x1234U);
    EXPECT_EQ(rig.engine.orders(), 0U);
}

// The write a single without encodings sends for `closed`, as order
// `ticket` of `rig`: the request logged, or none.
std::optional<LoggedRequest> single_write(Rig& rig, std::uint64_t ticket,
                                          bool closed) {
    const CompiledOutput single{.name = "d1.out", .kind = OutputKind::SINGLE};
    const OrderChoice choice = order_choice(
        single, bool_value(closed),
        RawValue{
            .kind = RawKind::BOOL, .width = 1, .pattern = closed ? 1U : 0U});
    EngineOrder order = rig.order(ticket, 0, choice.pattern);
    order.width = choice.width;
    order.list = choice.list;
    rig.engine.add_order(order);
    if (!rig.run_until_writes(ticket, rig.clock.monotonic_ns() + 2 * SECOND)) {
        return std::nullopt;
    }
    return rig.writes().back();
}

TEST(EngineOrders, ASingleWithoutEncodingsWritesTheWholeRegisterZeroOrOne) {
    // The lead's ruling on PR 214 (CS 7.2; D-181): a single without `on`
    // and `off` writes the exact inverse of its read. On a whole 16-bit
    // register: 0x0001 for on and 0x0000 for off, one unit.
    Rig rig;
    rig.start();
    const LoggedRequest closed =
        single_write(rig, 1, true).value_or(LoggedRequest{});
    EXPECT_EQ(closed.first, TARGET);
    EXPECT_EQ(closed.count, 1U);
    EXPECT_EQ(closed.value, 0x0001U);
    const LoggedRequest open =
        single_write(rig, 2, false).value_or(LoggedRequest{.value = 7});
    EXPECT_EQ(open.first, TARGET);
    EXPECT_EQ(open.count, 1U);
    EXPECT_EQ(open.value, 0x0000U);
    rig.run_until(rig.clock.monotonic_ns() + SECOND);
    EXPECT_EQ(rig.host.ends.size(), 2U);
}

TEST(EngineOrders, AWriteStepHasNoStopWakeAndAnAbortiveClose) {
    // D-181 (DI 10; the committee's MUST 2 and 6): from the first byte to
    // the answer the stop cannot abandon the step, and a close is a reset;
    // both are restored after it. Reads keep the wake.
    constexpr int STOP_WAKE = 42;
    Rig rig;
    rig.transport.set_wake(STOP_WAKE);
    rig.start();
    rig.engine.add_order(rig.order(7));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.transport.aborts(), (std::vector<bool>{true, false}));
    EXPECT_EQ(rig.transport.wake(), STOP_WAKE);
    // Each send's wake: none for the one write, the stop's for every read.
    const auto& sends = rig.transport.sends();
    const auto writes = std::count_if(
        sends.begin(), sends.end(),
        [](const std::pair<int, bool>& send) { return send.second; });
    const auto right = std::count_if(
        sends.begin(), sends.end(), [](const std::pair<int, bool>& send) {
            return send.first == (send.second ? -1 : STOP_WAKE);
        });
    EXPECT_EQ(writes, 1);
    EXPECT_EQ(static_cast<std::size_t>(right), sends.size());
}

TEST(EngineOrders, AListBetweenItsStepsIsInProgress) {
    // D-181: what the worker steps on for at the stop.
    Rig rig(2, 1, TransportKind::TCP, 100 * MILLISECOND);
    rig.start();
    rig.engine.add_order(rig.order(1));
    EXPECT_FALSE(rig.engine.order_in_progress());  // queued, not started
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    EXPECT_TRUE(rig.engine.order_in_progress());
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_FALSE(rig.engine.order_in_progress());
}

TEST(EngineOrders, AtTheStopOnlyTheStepsOfAListInProgressAreSent) {
    // DI 10, the committee's MUST 5 on PR 214 (D-181): a list of two
    // writes to unit 1, 1 s apart (its write interval), and unit 2 polled
    // every 200 ms. The stop comes after the first write: the second is
    // sent in its time, and nothing else, then nothing at all; an order
    // queued and not started is not sent either.
    Rig rig(2, 2, TransportKind::TCP, SECOND);
    rig.start();
    rig.engine.add_order(rig.order(1));
    ASSERT_TRUE(rig.run_until_writes(1, 3 * SECOND));
    rig.engine.add_order(rig.order(2, 1));
    rig.engine.finish_started();
    const std::size_t from = rig.bus.log().size();
    rig.run_until(rig.clock.monotonic_ns() + 3 * SECOND);
    const auto after = std::span(rig.bus.log()).subspan(from);
    ASSERT_EQ(after.size(), 1U);
    EXPECT_TRUE(after[0].write);
    EXPECT_EQ(after[0].unit_id, 1U);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().ticket, 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_FALSE(rig.engine.order_in_progress());
}

TEST(EngineOrders, AListIsSentInOrderWithNothingBetweenItsWrites) {
    // 6.6, 8.5: three writes to one unit, no read of it between them; the
    // last send's time is the freshness reference (#104; D-180).
    Rig rig(3);
    rig.start();
    const std::size_t before = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 0, 0x0042));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_LT(rig.end().first_sent_ns, rig.end().last_sent_ns);
    EXPECT_EQ(three_from_first_write(rig.bus, before),
              (std::vector<std::uint32_t>{TARGET, TARGET + 1, TARGET + 2}));
    EXPECT_EQ(rig.bus.value(1, 0, TARGET), 0x42U);
    EXPECT_EQ(rig.bus.value(1, 0, TARGET + 2), 0xA2U);
    EXPECT_EQ(rig.host.claims.size(), 1U);  // a list claims once
}

TEST(EngineOrders, AListRefusedPartWayIsPartialAndTheRestIsNotSent) {
    Rig rig(3);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::OK, 0}, {WriteAnswer::REFUSED, 9}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL, 9));
    EXPECT_EQ(rig.writes().size(), 2U);
}

TEST(EngineOrders, AWriteIsNeverRetriedWhateverItsEnd) {
    // 8.9, conformance test 25: busy, refused, silent: one write each.
    const std::vector<std::pair<WriteAnswer, Answer>> cases{
        {WriteAnswer::BUSY, of(SCADA_RESULT_REJECTED, Reason::BUSY, BUSY_CODE)},
        {WriteAnswer::REFUSED,
         of(SCADA_RESULT_REJECTED, Reason::REJECTED_LOCAL, 22)},
        {WriteAnswer::SILENT, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE)},
        {WriteAnswer::GARBAGE, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE)},
        {WriteAnswer::UNREACHABLE,
         of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL, UNREACHABLE_CODE)},
        {WriteAnswer::TARGET_SILENT,
         of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE, TARGET_SILENT_CODE)},
        {WriteAnswer::ECHO_OTHER,
         of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE)},
    };
    for (const auto& [how, expected] : cases) {
        Rig rig;
        rig.start();
        rig.bus.script_writes(1, {{how, 22}});
        rig.engine.add_order(rig.order(1));
        rig.run_until(5 * SECOND);
        ASSERT_EQ(rig.host.ends.size(), 1U) << static_cast<int>(how);
        EXPECT_EQ(rig.end().answer, expected) << static_cast<int>(how);
        EXPECT_TRUE(rig.end().sent);
        EXPECT_EQ(rig.writes().size(), 1U) << static_cast<int>(how);
    }
}

TEST(EngineOrders, AWriteAGatewayForwardedKeepsItsConnection) {
    // R-19 (D-182): TIMEOUT NO_RESPONSE, sent once, and the stream intact:
    // no close, no reconnect. The device executed it, as a forwarded write
    // may have been.
    Rig rig;
    rig.start();
    const std::size_t connects = rig.transport.connect_times().size();
    rig.bus.script_writes(1, {{WriteAnswer::TARGET_SILENT, 0}});
    rig.engine.add_order(rig.order(1, 0, 0x55));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE,
                                   TARGET_SILENT_CODE));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.writes().size(), 1U);
    EXPECT_EQ(rig.engine.counts().own_closes, 0U);
    EXPECT_EQ(rig.transport.connect_times().size(), connects);
    EXPECT_EQ(rig.bus.value(1, 0, TARGET), 0x55U);
}

// --- The refusal at execution (D-180) ------------------------------------

TEST(EngineOrders, ADeviceNotRunningSendsNothing) {
    Rig rig;
    rig.bus.fault(1, SimBus::Fault::SILENT);
    rig.run_until(5 * SECOND);  // demoted by now
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
    rig.engine.add_order(rig.order(3));
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.host.claims, (std::vector<std::uint64_t>{3}));
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AnEpochThatMovedSendsNothing) {
    // A restart between check 8 and the execution (D-151, D-180).
    Rig rig;
    rig.start();
    const EngineOrder order = rig.order(4);
    rig.host.epochs[0] = order.epoch + 2;
    rig.engine.add_order(order);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AnOrderExpiredInTheQueueSendsNothing) {
    // Check 11, conformance test 23.
    Rig rig;
    rig.start();
    rig.engine.add_order(rig.order(5, 0, 0, -1));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AnOrderExpiredBeforeItsEncodingIsNeverEncoded) {
    // Check 11 comes before the encoding (#402): an order already expired
    // takes no transaction id. Without it the last-byte check ends the order
    // the same way, after an encoding whose id never goes out. Each id
    // taken on this one connection went out in a frame.
    Rig rig;
    rig.start();
    rig.engine.add_order(rig.order(5, 0, 0, -1));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_TRUE(rig.writes().empty());
    ASSERT_EQ(rig.engine.counts().connects, 1U);
    ChannelState next = rig.engine.channel_state();  // a copy
    EXPECT_EQ(std::uint64_t{next.take_transaction_id()},
              rig.engine.counts().requests);
}

TEST(EngineOrders, AListThatExpiresPartWayIsPartial) {
    // 8.7, conformance test 23: the second write's time-out ends after the
    // expiry; the third is not sent.
    Rig rig(3);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::OK, 0}, {WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(6, 0, 0, 50 * MILLISECOND));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_EQ(rig.writes().size(), 2U);
}

// --- Check 6 again at the first byte (8.2 check 11, R-21) ----------------

TEST(EngineOrders,
     AnAutoOrderWhosePanelWentLocalIsNotAuthorisedAndSendsNothing) {
    // Admitted while the panel was remote, the panel local at its first
    // byte: NOT_AUTHORISED LOCAL_AUTHORITY, claimed and ended, nothing sent.
    Rig rig;
    rig.start();
    rig.host.authority = false;
    EngineOrder order = rig.order(1);
    order.auto_source = true;
    rig.engine.add_order(order);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_NOT_AUTHORISED, Reason::LOCAL_AUTHORITY));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_TRUE(rig.writes().empty());
    EXPECT_EQ(rig.host.authority_asked, (std::vector<std::uint32_t>{0}));
    rig.host.expect_once_each();
}

TEST(EngineOrders, AnAutoOrderWhosePanelIsRemoteIsSent) {
    Rig rig;
    rig.start();
    EngineOrder order = rig.order(1);
    order.auto_source = true;
    rig.engine.add_order(order);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.writes().size(), 1U);
    EXPECT_EQ(rig.host.authority_asked.size(), 1U);
}

TEST(EngineOrders, AnOrderOfAnotherSourceIsNotCheckedAgain) {
    // OPERATOR and REMOTE are not blocked by the panel (check 6 is AUTO's).
    Rig rig;
    rig.start();
    rig.host.authority = false;
    rig.engine.add_order(rig.order(1));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.writes().size(), 1U);
    EXPECT_TRUE(rig.host.authority_asked.empty());
}

TEST(EngineOrders, AnAutoListIsCheckedOnceAndNeverBetweenItsSteps) {
    // The panel goes local after the first byte: the list goes on, all
    // three writes sent and the order OK (8.5: a list is not cut by it).
    Rig rig(3);
    rig.start();
    rig.host.local_after_ask = true;
    EngineOrder order = rig.order(1);
    order.auto_source = true;
    rig.engine.add_order(order);
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, Answer{});
    EXPECT_EQ(rig.writes().size(), 3U);
    EXPECT_EQ(rig.host.authority_asked.size(), 1U);
}

TEST(EngineOrders, AClaimTheStopTookSendsAndPostsNothing) {
    Rig rig;
    rig.start();
    rig.host.grant = false;
    rig.engine.add_order(rig.order(8));
    rig.run_until(2 * SECOND);
    EXPECT_TRUE(rig.host.ends.empty());
    EXPECT_EQ(rig.host.claims, (std::vector<std::uint64_t>{8}));
    EXPECT_TRUE(rig.writes().empty());
    EXPECT_EQ(rig.engine.orders(), 0U);
}

TEST(EngineOrders, AnOrderThatCannotRunIsEndedAtOnce) {
    Rig rig;
    rig.start();
    EngineOrder none = rig.order(1);
    none.output = 5;  // no such output
    rig.engine.add_order(none);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    EngineOrder off = rig.order(2);
    off.list = OrderList::OFF;  // the output has no off list
    rig.engine.add_order(off);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    // A full queue: the command thread's rule broken (2.4).
    for (std::uint64_t ticket = 10; ticket < 10 + DEFAULT_PENDING_ORDERS + 1;
         ++ticket) {
        rig.engine.add_order(rig.order(ticket));
    }
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::BUSY));
    EXPECT_EQ(rig.end().ticket, 10 + DEFAULT_PENDING_ORDERS);
    EXPECT_TRUE(rig.writes().empty());
}

// --- The connection after a write (7.3) ----------------------------------

TEST(EngineOrders, AWriteThatTimesOutClosesTheStreamAndIsNotSentAgain) {
    // Conformance test 24, 25: TIMEOUT NO_RESPONSE, the connection closed
    // abortively and reopened, the write not sent again.
    Rig rig;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    const int connects = rig.transport.connects();
    rig.engine.add_order(rig.order(1));
    rig.run_until(5 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
    EXPECT_GT(rig.transport.connects(), connects);
    EXPECT_EQ(rig.writes().size(), 1U);
}

// D-372: a write's answer (6 bytes) that a gateway forwards in pieces of 2,
// `gap_ns` apart, over the 20 ms margin; `rig` started, its device
// RUNNING. The order is the next send to the unit: orders go first.
void write_answered_in_pieces(Rig& rig, std::int64_t gap_ns) {
    rig.transport.chunked(1, 2, gap_ns);
    rig.engine.add_order(rig.order(1));
    rig.run_until(rig.clock.monotonic_ns() + SECOND);
}

TEST(EngineOrders, OnRtuOverTcpAWriteAnsweredInPiecesIsOk) {
    // 7.1, D-372: the rest of the answer has the write's time-out, not the
    // 20 ms margin. The result is the device's answer, OK, and the
    // connection stays (7.3).
    Rig rig(1, 1, TransportKind::RTU_OVER_TCP);
    rig.start();
    write_answered_in_pieces(rig, 30 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(rig.writes().size(), 1U);
}

TEST(EngineOrders, OnTcpAWriteAnsweredInPiecesTimesOutAndCloses) {
    // 7.1: `tcp` keeps the margin. The same answer is broken after its
    // first piece: TIMEOUT NO_RESPONSE, the stream closed abortively
    // (7.3), the write not sent again.
    Rig rig(1, 1, TransportKind::TCP);
    rig.start();
    write_answered_in_pieces(rig, 30 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
    EXPECT_EQ(rig.writes().size(), 1U);
}

TEST(EngineOrders, OnRtuOverTcpAWritesPiecesHaveItsWriteTimeOut) {
    // D-372: a write's second stage is its own `write_timeout` (300 ms
    // here), not the read `timeout` (100 ms): pieces 70 ms apart, 140 ms
    // from the first byte to the last, are answered.
    CompiledChannel channel = channel_with_outputs(
        1, 1, TransportKind::RTU_OVER_TCP, 0, 0);
    channel.devices[0].failure.write_timeout_ns = 300 * MILLISECOND;
    Rig rig(std::move(channel));
    rig.start();
    write_answered_in_pieces(rig, 70 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
}

// Device 1 of `rig` is as it was: RUNNING in the same epoch (no loss, no
// identity check again), its point GOOD without COMM_FAIL.
bool second_device_kept(const Rig& rig, std::uint64_t epoch) {
    const RecordingTags::Written point = rig.tags.point(1, 0);
    return rig.engine.failures().state(1) == DeviceStatus::RUNNING &&
           rig.engine.failures().epoch(1) == epoch &&
           point.quality == tag::Quality::GOOD &&
           !rig.tags.has_flag(1, 0, tag::QualityFlag::COMM_FAIL);
}

// Runs `rig` for 2 s a millisecond at a time: whether device 1 was kept at
// every step, and its point's writes when the reconnect was first seen.
std::pair<bool, int> watch_the_reconnect(Rig& rig, std::uint64_t epoch,
                                         int connects) {
    bool kept = true;
    int polled_at_reconnect = 0;
    const std::int64_t until = rig.clock.monotonic_ns() + (2 * SECOND);
    while (rig.clock.monotonic_ns() < until) {
        rig.run_until(rig.clock.monotonic_ns() + MILLISECOND);
        kept = kept && second_device_kept(rig, epoch);
        if (polled_at_reconnect == 0 && rig.transport.connects() > connects) {
            polled_at_reconnect = rig.tags.point(1, 0).writes;
        }
    }
    return {kept, polled_at_reconnect};
}

TEST(EngineOrders, AWriteTimeOutsReconnectKeepsTheOtherDevices) {
    // Conformance test 36: the write to unit 1 times out, the connection is
    // closed abortively and reopened at once, well within one request
    // deadline. Unit 2's device keeps its value, state and epoch at every
    // millisecond, and is polled again after the reconnect.
    Rig rig(1, 2);
    rig.start();
    const std::uint64_t epoch = rig.engine.failures().epoch(1);
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    const int connects = rig.transport.connects();
    rig.engine.add_order(rig.order(1));
    const auto [kept, polled_at_reconnect] =
        watch_the_reconnect(rig, epoch, connects);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
    EXPECT_GT(rig.transport.connects(), connects);
    EXPECT_TRUE(kept);
    EXPECT_GT(rig.tags.point(1, 0).writes, polled_at_reconnect);
    EXPECT_EQ(rig.engine.counts().losses, 0U);
}

TEST(EngineOrders, AWriteThatTimesOutOnASerialLineKeepsTheLine) {
    Rig rig(1, 1, TransportKind::SERIAL);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(5 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(rig.writes().size(), 1U);
}

TEST(EngineOrders, ASendThatFailsIsCommFailWithNothingSent) {
    Rig rig;
    rig.start();
    rig.transport.failed_sends(1);
    const std::uint64_t losses = rig.engine.counts().losses;
    rig.engine.add_order(rig.order(1));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.engine.counts().losses, losses + 1);  // the connection
}

TEST(EngineOrders, APartialSendMayHaveArrived) {
    Rig rig;
    rig.start();
    rig.transport.partial_sends(1);
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
    EventRecord closed;
    ASSERT_TRUE(rig.engine.take_channel_event(ChannelEvent::CLOSED, closed));
    EXPECT_EQ(closed.reason, static_cast<std::uint8_t>(CloseReason::PARTIAL));
}

TEST(EngineOrders, AWriteNotAnsweredOnAStreamIsClosedForAWriteTimeOut) {
    // #403: a silent device is not a cut frame; the close says which.
    Rig rig;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
    EventRecord closed;
    ASSERT_TRUE(rig.engine.take_channel_event(ChannelEvent::CLOSED, closed));
    EXPECT_EQ(closed.count, 1U);
    EXPECT_EQ(closed.reason,
              static_cast<std::uint8_t>(CloseReason::WRITE_TIMEOUT));
}

TEST(EngineOrders, APeerThatClosedBeforeTheWriteGetsNothing) {
    // 7.3: the close is seen right before the first byte: the step's own
    // check still saw the connection open.
    Rig rig;
    rig.start();
    rig.transport.close_by_peer_after_checks(1);
    const std::uint64_t requests = rig.engine.counts().requests;
    rig.engine.add_order(rig.order(1));
    rig.run_until(SECOND + (SECOND / 2));
    EXPECT_EQ(rig.engine.counts().requests, requests);  // no send tried
    ASSERT_GE(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends.front().answer,
              of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_FALSE(rig.host.ends.front().sent);
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AListInProgressWhenTheConnectionIsLostIsPartial) {
    // A write interval of 50 ms between the writes of a list; the peer
    // closes after the first: the new connection ends the order (8.6 rule
    // 3), PARTIAL, and the rest is never sent.
    Rig rig(3, 1, TransportKind::TCP, 50 * MILLISECOND);
    rig.start();
    rig.engine.add_order(rig.order(1));
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    ASSERT_EQ(rig.writes().size(), 1U);
    ASSERT_TRUE(rig.host.ends.empty());
    rig.transport.close_by_peer();
    rig.run_until(5 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_TRUE(rig.end().sent);
    EXPECT_EQ(rig.writes().size(), 1U);
    EXPECT_EQ(rig.engine.orders(), 0U);
}

TEST(EngineOrders,
     AChainOfTheFeedbacksUnitInterruptedByAnOrderPublishesNothing) {
    // #104, the 6b precondition; D-180: device 0 (unit 1) reads a point and
    // its companion in two chained requests; an order to device 1 (unit 2),
    // whose output's feedback is on device 0, goes between them. Nothing
    // read before the write is published after it: the chain is read
    // again, and its next publication has the value the device holds after
    // the write.
    CompiledChannel channel = make_channel(
        {{.name = "a",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}},
         {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 4});
    channel.devices[1].outputs.push_back(
        CompiledOutput{.name = "b.out",
                       .point = 0,
                       .value = list_of_writes(2, 1),
                       .feedback_device = 0});
    SimBus bus = bus_of(2);
    bus.set(1, 0, 0, 1);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    Host host;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    (void)run_engine(engine, clock, SECOND);
    ASSERT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    // Step until the chain's first request (unit 1, register 0) is read.
    const std::size_t seen = bus.log().size();
    ASSERT_TRUE(step_until(engine, clock, 3 * SECOND, [&] {
        const auto log = std::span(bus.log()).subspan(seen);
        return std::any_of(log.begin(), log.end(),
                           [](const LoggedRequest& request) {
                               return !request.write && request.unit_id == 1 &&
                                      request.first == 0;
                           });
    }));
    const int before = tags.point(0, 0).writes;
    bus.set(1, 0, 0, 2);
    engine.add_order(
        EngineOrder{.ticket = 1,
                    .expiry_ns = clock.monotonic_ns() + (10 * SECOND),
                    .device = 1,
                    .width = 16});
    (void)step_until(engine, clock, 5 * SECOND,
                     [&] { return tags.point(0, 0).writes != before; });
    ASSERT_EQ(host.ends.size(), 1U);
    EXPECT_EQ(tags.point(0, 0).writes, before + 1);
    EXPECT_EQ(tags.point(0, 0).value, 2);  // read after the write
}

// True when, from `from` on, unit `unit` has read its chain's first
// request (register 0) and not yet its second (register 100).
bool chain_started(const SimBus& bus, std::size_t from, std::uint8_t unit) {
    bool open = false;
    for (const LoggedRequest& request : std::span(bus.log()).subspan(from)) {
        if (!request.write && request.unit_id == unit) {
            open = request.first == 0 || (open && request.first != 100);
        }
    }
    return open;
}

bool is_write(const LoggedRequest& request) {
    return request.write;
}

// The first read of `unit` at register `first` in `log`.
std::span<const LoggedRequest>::iterator find_read(
    std::span<const LoggedRequest> log, std::uint8_t unit,
    std::uint32_t first) {
    return std::find_if(log.begin(), log.end(),
                        [unit, first](const LoggedRequest& request) {
                            return !request.write && request.unit_id == unit &&
                                   request.first == first;
                        });
}

// Devices 0 (unit 1) and 2 (unit 3) each read a point and its companion
// in two chained requests, 50 ms apart by their units' pacing; device 1
// (unit 2) has an output whose feedback is on device 0.
CompiledChannel two_paced_chains() {
    const Pacing paced{.min_request_interval_ns = 50 * MILLISECOND};
    const std::vector<PointSpec> chained{{.first = 0, .companions = {1}},
                                         {.first = 100}};
    CompiledChannel channel = make_channel(
        {{.name = "a", .unit_id = 1, .points = chained, .pacing = paced},
         {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 2)},
         {.name = "c", .unit_id = 3, .points = chained, .pacing = paced}},
        ReadRules{.max_units = 4});
    channel.devices[1].outputs.push_back(
        CompiledOutput{.name = "b.out",
                       .point = 0,
                       .value = list_of_writes(2, 1),
                       .feedback_device = 0});
    return channel;
}

// True when `log` has a write before a read of `unit` at `first`.
bool write_before_read(std::span<const LoggedRequest> log, std::uint8_t unit,
                       std::uint32_t first) {
    const auto write = std::find_if(log.begin(), log.end(), is_write);
    const auto read = find_read(log, unit, first);
    return write != log.end() && read != log.end() && write < read;
}

TEST(EngineOrders, AChainOfAnotherUnitIsPublishedWhole) {
    // The delta check of PR 210, B1 (5.5, P9): devices 0 (unit 1) and 2
    // (unit 3) each read a point and its companion in two chained requests,
    // 50 ms apart by their units' pacing, so that both chains are in
    // progress at once. An order to device 1 (unit 2), whose output's
    // feedback is on device 0, goes between: it drops the chain on unit 1
    // and not the one on unit 3, which is published whole, the point with
    // its companion, never the companion alone.
    const CompiledChannel channel = two_paced_chains();
    SimBus bus = bus_of(3);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    Host host;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    (void)run_engine(engine, clock, SECOND);
    ASSERT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    // Step until both chains have read their first request (register 0)
    // and neither its second (register 100).
    const std::size_t seen = bus.log().size();
    ASSERT_TRUE(step_until(engine, clock, 3 * SECOND, [&] {
        return chain_started(bus, seen, 1) && chain_started(bus, seen, 3);
    }));
    const int point = tags.point(2, 0).writes;
    const int companion = tags.point(2, 1).writes;
    const std::size_t at_order = bus.log().size();
    engine.add_order(
        EngineOrder{.ticket = 1,
                    .expiry_ns = clock.monotonic_ns() + (10 * SECOND),
                    .device = 1,
                    .width = 16});
    // Unit 3's second request, and its chain's publication.
    (void)step_until(engine, clock, 5 * SECOND, [&] {
        return tags.point(2, 1).writes != companion ||
               tags.point(2, 0).writes != point;
    });
    ASSERT_EQ(host.ends.size(), 1U);
    const auto log = std::span(bus.log()).subspan(at_order);
    // The order went between unit 3's two requests.
    EXPECT_TRUE(write_before_read(log, 3, 100));
    EXPECT_EQ(tags.point(2, 1).writes, companion + 1);
    EXPECT_EQ(tags.point(2, 0).writes, point + 1);  // with its companion
    host.expect_once_each();
}

TEST(EngineOrders, ADroppedChainWhoseRestartFailsPublishesNothingOld) {
    // The delta check of PR 210, B1: the worker drops what it held of a
    // chain the order dropped. Device 0 (unit 1) reads a point (register
    // 0) and its companion (register 100) in two chained requests; after
    // the first, an order to device 1 (unit 2), whose output's feedback is
    // on device 0, goes between, and register 0 no longer answers. The
    // chain read again fails at its first request: the value read before
    // the write is never published after it.
    CompiledChannel channel = make_channel(
        {{.name = "a",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}},
         {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 2)}},
        ReadRules{.max_units = 4});
    channel.devices[1].outputs.push_back(
        CompiledOutput{.name = "b.out",
                       .point = 0,
                       .value = list_of_writes(2, 1),
                       .feedback_device = 0});
    SimBus bus = bus_of(2);
    bus.set(1, 0, 0, 1);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    Host host;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    (void)run_engine(engine, clock, SECOND);
    ASSERT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    // Step until the chain's first request (unit 1, register 0) is read.
    const std::size_t seen = bus.log().size();
    ASSERT_TRUE(step_until(engine, clock, 3 * SECOND, [&] {
        const auto log = std::span(bus.log()).subspan(seen);
        return std::any_of(log.begin(), log.end(),
                           [](const LoggedRequest& request) {
                               return !request.write && request.unit_id == 1 &&
                                      request.first == 0;
                           });
    }));
    bus.set(1, 0, 0, 2);
    bus.silent_from(1, 0, 0);
    const int before = tags.point(0, 0).writes;
    const std::size_t at_order = bus.log().size();
    const std::size_t written = tags.history().size();
    engine.add_order(
        EngineOrder{.ticket = 1,
                    .expiry_ns = clock.monotonic_ns() + (10 * SECOND),
                    .device = 1,
                    .width = 16});
    // The chain read again: its companion's request after the write.
    ASSERT_TRUE(step_until(engine, clock, 5 * SECOND, [&] {
        const auto log = std::span(bus.log()).subspan(at_order);
        return std::any_of(log.begin(), log.end(),
                           [](const LoggedRequest& request) {
                               return !request.write && request.unit_id == 1 &&
                                      request.first == 100;
                           });
    }));
    (void)run_engine(engine, clock, clock.monotonic_ns() + MILLISECOND);
    ASSERT_EQ(host.ends.size(), 1U);
    EXPECT_GT(tags.point(0, 0).writes, before);
    const auto after = std::span(tags.history()).subspan(written);
    EXPECT_TRUE(std::none_of(after.begin(), after.end(),
                             [](const RecordingTags::Logged& logged) {
                                 return logged.device == 0 &&
                                        logged.point == 0 &&
                                        logged.written.quality ==
                                            tag::Quality::GOOD;
                             }))
        << "the value read before the write was published after it";
}

// --- The review of PR 210 --------------------------------------------------

TEST(EngineOrders, AListInProgressAtACloseEndsOncePartial) {
    // MUST 1: a list on unit 1 has sent its first write (a write interval
    // of 100 ms holds the rest); a write on unit 2 times out and closes the
    // connection, which does not come back before the list's expiry. The
    // list ends once, PARTIAL, and is not claimed again.
    Rig rig(3, 2, TransportKind::TCP, 100 * MILLISECOND);
    rig.start();
    rig.bus.script_writes(2, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1, 0, 0x11, 500 * MILLISECOND));
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    rig.transport.refuse_connects(100, MILLISECOND);
    rig.engine.add_order(rig.order(2, 1));
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    const auto list =
        std::find_if(rig.host.ends.begin(), rig.host.ends.end(),
                     [](const OrderEnd& end) { return end.ticket == 1; });
    ASSERT_NE(list, rig.host.ends.end());
    EXPECT_EQ(list->answer, of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_TRUE(list->sent);
}

TEST(EngineOrders, TheConnectionIsClosedBeforeTheResult) {
    // MUST 2 (7.3): when the result of a write that timed out is posted,
    // its connection is closed already.
    Rig rig;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    int closes_at_end = -1;
    rig.host.on_end = [&](const OrderEnd& /*end*/) {
        closes_at_end = rig.transport.abortive_closes();
    };
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(closes_at_end, 1);
}

TEST(EngineOrders, ALateAnswerOnASerialLineIsNotTheNextWritesAnswer) {
    // MUST 3 (7.2): at 9,600 bit/s the first write gets no answer by its
    // deadline, and bytes of a late answer arrive 100 us after it. The
    // second write waits for the quiet time, the late bytes are discarded,
    // and it takes its own answer: OK.
    Rig rig(1, 1, TransportKind::SERIAL);
    rig.channel.line.bit_rate = 9600;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1));
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    const std::int64_t sent = rig.writes().front().time_ns;
    const std::int64_t deadline =
        sent + frame_time_ns(rig.channel.line, REQUEST_BYTES + 2) +
        rig.channel.devices[0].failure.write_timeout_ns;
    // A frame no answer has: taken as the next write's, it breaks it.
    rig.transport.inject(
        {std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xEE},
         std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0}},
        deadline + (MILLISECOND / 10));
    rig.engine.add_order(rig.order(2));
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.host.ends[0].answer,
              of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.host.ends[1].answer, of(SCADA_RESULT_OK, Reason::NONE));
}

TEST(EngineOrders, TheWholeWaitEndsByTheExpiry) {
    // MUST 4 (8.7): at 1,200 bit/s the frame times exceed the time left; a
    // write sent with 600 ms left, and a time-out of 1 s, ends by its
    // expiry, not after the frame times and the margin.
    Rig rig(1, 1, TransportKind::SERIAL);
    rig.channel.line.bit_rate = 1200;
    rig.channel.devices[0].failure.timeout_ns = SECOND;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    std::int64_t ended_ns = 0;
    rig.host.on_end = [&](const OrderEnd& /*end*/) {
        ended_ns = rig.clock.monotonic_ns();
    };
    const EngineOrder order = rig.order(1, 0, 0, 600 * MILLISECOND);
    rig.engine.add_order(order);
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_TRUE(rig.end().sent);
    EXPECT_LE(ended_ns, order.expiry_ns);
}

TEST(EngineOrders, AWriteWhoseLastByteWouldLeaveAfterTheExpiryIsNotStarted) {
    // MUST 4: 13 bytes at 1,200 bit/s take about 108 ms; with 50 ms left
    // nothing is sent.
    Rig rig(1, 1, TransportKind::SERIAL);
    rig.channel.line.bit_rate = 1200;
    rig.channel.devices[0].failure.timeout_ns = SECOND;
    rig.start();
    rig.engine.add_order(rig.order(1, 0, 0, 50 * MILLISECOND));
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AnOrderAtItsExpiryInstantIsExpired) {
    // MUST 5: the expiry is the first instant at which it is expired, as
    // the tag library has it.
    Rig rig;
    rig.start();
    rig.engine.add_order(rig.order(1, 0, 0, 0));
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, WriteTimeOutsCountTowardDemotion) {
    // MUST 6 (7.4): a device polled every 10 s; three writes that time out
    // (demote_after 3) demote it, as three reads would.
    Rig rig(1, 1, TransportKind::SERIAL, 0, 2);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0},
                              {WriteAnswer::SILENT, 0},
                              {WriteAnswer::SILENT, 0}});
    // Its state when the third write ends: a probe recovers it later, as
    // the device answers reads.
    DeviceStatus at_third = DeviceStatus::RUNNING;
    rig.host.on_end = [&](const OrderEnd& end) {
        if (end.ticket == 3) {
            at_third = rig.engine.failures().state(0);
        }
    };
    for (std::uint64_t ticket = 1; ticket <= 3; ++ticket) {
        rig.engine.add_order(rig.order(ticket));
    }
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(at_third, DeviceStatus::DEMOTED);
}

TEST(EngineOrders, AWritesAnswerIsAValidAnswer) {
    // MUST 7 (7.3): after a write's time-out closes the connection, the
    // next valid answer is a write's; a second close then reconnects at
    // once, as after any valid answer, not after the back-off.
    Rig rig(1, 1, TransportKind::TCP, 0, 2);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0},
                              {WriteAnswer::OK, 0},
                              {WriteAnswer::SILENT, 0}});
    for (std::uint64_t ticket = 1; ticket <= 3; ++ticket) {
        rig.engine.add_order(rig.order(ticket));
    }
    rig.run_until(4 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(rig.host.ends[1].answer, of(SCADA_RESULT_OK, Reason::NONE));
    const auto& connects = rig.transport.connect_times();
    ASSERT_GE(connects.size(), 3U);
    // Third connect: right after the third write's close.
    EXPECT_LT(connects[2] - rig.host.ends[2].last_sent_ns,
              rig.channel.connection.reconnect_min_ns);
}

TEST(EngineOrders, AWritesAnswerEmptiesTheRunOfTimeOuts) {
    // The delta check of PR 210, S1 (7.3): on `tcp`, the reads of unit 1
    // stop being answered and add to the run of consecutive time-outs; the
    // answer to a write on unit 2 (polled every 10 s) is a valid answer and
    // empties the run.
    CompiledChannel channel =
        make_channel({{.name = "a", .unit_id = 1, .points = adjacent(0, 1, 0)},
                      {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 2)}},
                     ReadRules{.max_units = 4});
    channel.transport = TransportKind::TCP;
    channel.devices[0].failure.timeout_ns = 100 * MILLISECOND;
    channel.devices[1].outputs.push_back(CompiledOutput{
        .name = "b.out", .point = 0, .value = list_of_writes(2, 1)});
    SimBus bus = bus_of(2);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    Host host;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    (void)run_engine(engine, clock, SECOND);
    ASSERT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    bus.silent_from(1, 0, 0);
    ASSERT_TRUE(
        step_until(engine, clock, clock.monotonic_ns() + (5 * SECOND),
                   [&] { return engine.failures().timeout_run() >= 1; }));
    std::uint32_t run = UINT32_MAX;
    host.on_end = [&](const OrderEnd& /*end*/) {
        run = engine.failures().timeout_run();
    };
    engine.add_order(
        EngineOrder{.ticket = 1,
                    .expiry_ns = clock.monotonic_ns() + (10 * SECOND),
                    .device = 1,
                    .width = 16});
    (void)step_until(engine, clock, clock.monotonic_ns() + (5 * SECOND),
                     [&] { return !host.ends.empty(); });
    ASSERT_EQ(host.ends.size(), 1U);
    EXPECT_EQ(host.ends[0].answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(run, 0U);
    host.expect_once_each();
}

TEST(EngineOrders, SteadyWritesStarveNoChainOfAnotherUnit) {
    // MUST 8: an order to unit 2 every 250 ms for 20 s; unit 1 reads a
    // point and its companion in two chained requests every 200 ms. Its
    // chain is still published about every period.
    CompiledChannel channel = make_channel(
        {{.name = "a",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}},
         {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 2)}},
        ReadRules{.max_units = 4});
    channel.devices[1].outputs.push_back(CompiledOutput{
        .name = "b.out", .point = 0, .value = list_of_writes(2, 1)});
    SimBus bus = bus_of(2);
    SimClock clock;
    SimTransport transport(bus, clock, LATENCY);
    RecordingTags tags;
    const TestProtocol protocol;
    Host host;
    ChannelEngine engine(channel, protocol, transport, clock, tags);
    engine.set_order_host(host);
    (void)run_engine(engine, clock, SECOND);
    const int before = tags.point(0, 0).writes;
    for (std::uint64_t ticket = 1; ticket <= 80; ++ticket) {
        engine.add_order(EngineOrder{.ticket = ticket,
                                     .expiry_ns = clock.monotonic_ns() + SECOND,
                                     .device = 1,
                                     .width = 16});
        (void)run_engine(engine, clock,
                         clock.monotonic_ns() + 250 * MILLISECOND);
    }
    EXPECT_EQ(host.ends.size(), 80U);
    // 20 s at 200 ms: about 100 publications; a starved chain had 0.
    EXPECT_GE(tags.point(0, 0).writes - before, 80);
    host.expect_once_each();
}

TEST(EngineOrders, AListStepAfterTheExpiryIsNotSent) {
    // MUST 9 (E4b): a write interval of 100 ms, an expiry 50 ms after the
    // first write: the second is not sent, PARTIAL.
    Rig rig(3, 1, TransportKind::TCP, 100 * MILLISECOND);
    rig.start();
    rig.engine.add_order(rig.order(1, 0, 0, 50 * MILLISECOND));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_EQ(rig.writes().size(), 1U);
}

TEST(EngineOrders, AListHoldsItsUnitAgainstDuePolls) {
    // MUST 9 (E34): a list of three at a write interval of 150 ms spans
    // two periods of the unit's 200 ms poll; no read of the unit between
    // its first and last write.
    Rig rig(3, 1, TransportKind::TCP, 150 * MILLISECOND);
    rig.start();
    const std::size_t before = rig.bus.log().size();
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(three_from_first_write(rig.bus, before),
              (std::vector<std::uint32_t>{TARGET, TARGET + 1, TARGET + 2}));
}

TEST(EngineOrders, ABrokenWriteAnswerOnTcpClosesTheConnection) {
    // MUST 9 (E9b, E23): 7.3.
    Rig rig;
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::GARBAGE, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
}

// What a write answered `how` leaves: its answer, the closes, the broken
// answers counted, the writes sent, the connects, and its ECHO_MISMATCH
// record of device 0.
struct AfterWrite {
    Answer answer;
    int abortive_closes = 0;
    std::uint64_t broken = 0;
    std::size_t writes = 0;
    std::uint64_t connects = 0;
    EventRecord echo;
    bool echo_noted = false;
};

AfterWrite after_write_answered(WriteAnswer how) {
    Rig rig;
    rig.start();
    rig.bus.script_writes(1, {{how, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    AfterWrite after;
    if (rig.host.ends.size() != 1U) {
        ADD_FAILURE() << rig.host.ends.size() << " ends";
        return after;
    }
    after.answer = rig.end().answer;
    after.abortive_closes = rig.transport.abortive_closes();
    after.broken = rig.engine.counts().broken;
    after.writes = rig.writes().size();
    after.connects = rig.engine.counts().connects;
    after.echo_noted =
        rig.engine.take_event(0, DeviceEvent::ECHO_MISMATCH, after.echo);
    return after;
}

TEST(EngineOrders, AnEchoMismatchIsExactlyABrokenWriteAnswerWithItsRecord) {
    // DI 0.20, D-285 (the owner's ruling on #105): TIMEOUT NO_RESPONSE, an
    // abortive close, counted broken, never sent again, as a broken
    // answer; and the record of what was sent and echoed.
    const AfterWrite broken = after_write_answered(WriteAnswer::GARBAGE);
    const AfterWrite mismatch = after_write_answered(WriteAnswer::ECHO_OTHER);
    EXPECT_EQ(mismatch.answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(mismatch.answer, broken.answer);
    EXPECT_EQ(mismatch.abortive_closes, 1);
    EXPECT_EQ(mismatch.abortive_closes, broken.abortive_closes);
    EXPECT_EQ(mismatch.broken, broken.broken);
    EXPECT_EQ(mismatch.writes, 1U);
    EXPECT_EQ(mismatch.connects, broken.connects);
    EXPECT_FALSE(broken.echo_noted);
    ASSERT_TRUE(mismatch.echo_noted);
    EXPECT_EQ(mismatch.echo.count, 1U);
    EXPECT_EQ(mismatch.echo.echo.echo_quantity,
              mismatch.echo.echo.sent_quantity + 1);
    EXPECT_EQ(mismatch.echo.echo.echo_address, mismatch.echo.echo.sent_address);
}

TEST(EngineOrders, AWriteTimeOutOnRtuOverTcpClosesTheConnection) {
    // MUST 9 (E8b, M7): the stream behind a gateway is closed like tcp.
    Rig rig(1, 1, TransportKind::RTU_OVER_TCP);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
}

TEST(EngineOrders, ALaterStepThatTimesOutClosesTheConnection) {
    // MUST 9: PARTIAL, and the connection closed before the result.
    Rig rig(2);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::OK, 0}, {WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_EQ(rig.transport.abortive_closes(), 1);
}

TEST(EngineOrders, ADisabledDeviceIsConfigMismatch) {
    // SHOULD 10 (8.8).
    Rig rig;
    rig.start();
    rig.channel.devices[0].enabled = false;
    rig.engine.add_order(rig.order(1));
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::CONFIG_MISMATCH));
    EXPECT_TRUE(rig.writes().empty());
}

TEST(EngineOrders, AValueWiderThanItsStepIsNotSent) {
    // SHOULD 12: 32 bits for one 16-bit unit.
    Rig rig;
    rig.start();
    EngineOrder order = rig.order(1, 0, 0x1234'5678);
    order.width = 32;
    rig.engine.add_order(order);
    rig.run_until(2 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
    EXPECT_TRUE(rig.writes().empty());
}

// --- Orders across a reconnect (conformance test 41) ---------------------

TEST(EngineOrders, AnOrderQueuedAcrossAReconnectRunsOnceAfterIt) {
    // Device 0's write times out with an order for device 1 queued: the
    // connection closes and reopens within `connect_timeout`, device 1
    // keeps its state and epoch, and its order runs exactly once.
    Rig rig(1, 2);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1, 0));
    rig.engine.add_order(rig.order(2, 1, 0x0777));
    rig.run_until(5 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.host.ends[0].ticket, 1U);
    EXPECT_EQ(rig.host.ends[1].ticket, 2U);
    EXPECT_EQ(rig.host.ends[1].answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.bus.value(2, 0, TARGET), 0x0777U);
    const auto writes = rig.writes();
    EXPECT_EQ(std::count_if(writes.begin(), writes.end(),
                            [](const LoggedRequest& request) {
                                return request.unit_id == 2;
                            }),
              1);
}

// #402: a list on unit 1 has sent its first write (a write interval of
// 100 ms holds the rest) when a write on unit 2 times out and the driver
// closes the connection; an order for unit 3, added with unit 2's, waits
// behind it in the queue. Runs the rig of three units and three-step lists
// through the close and the reconnect.
struct OwnCloseRun {
    // When the list ended: whether the scheduler still held it, and how
    // many orders it had queued.
    std::optional<bool> active_at_its_end;
    std::optional<std::size_t> queued_at_its_end;
};
OwnCloseRun run_a_list_through_an_own_close(Rig& rig) {
    OwnCloseRun run;
    rig.start();
    rig.bus.script_writes(2, {{WriteAnswer::SILENT, 0}});
    rig.host.on_end = [&rig, &run](const OrderEnd& end) {
        if (end.ticket == 1) {
            run.active_at_its_end = rig.engine.scheduler().order_active(0);
            run.queued_at_its_end = rig.engine.scheduler().pending_orders();
        }
    };
    rig.engine.add_order(rig.order(1, 0, 0x11));
    if (!rig.run_until_writes(1, 2 * SECOND)) {
        return run;
    }
    rig.engine.add_order(rig.order(2, 1));
    rig.engine.add_order(rig.order(3, 2, 0x0777));
    rig.run_until(rig.clock.monotonic_ns() + (5 * SECOND));
    return run;
}

// The writes the bus logged to `unit`.
std::ptrdiff_t writes_to(const Rig& rig, std::uint8_t unit) {
    const auto writes = rig.writes();
    return std::count_if(writes.begin(), writes.end(),
                         [unit](const LoggedRequest& request) {
                             return request.unit_id == unit;
                         });
}

// The end of order `ticket`, or none.
std::optional<OrderEnd> end_of(const Rig& rig, std::uint64_t ticket) {
    const auto found = std::find_if(
        rig.host.ends.begin(), rig.host.ends.end(),
        [ticket](const OrderEnd& end) { return end.ticket == ticket; });
    if (found == rig.host.ends.end()) {
        return std::nullopt;
    }
    return *found;
}

TEST(EngineOrders, AListEndedAtAnOwnCloseIsNoLongerHeldByTheScheduler) {
    // At the close the list ends, and the scheduler holds it no longer,
    // though its own `reconnect` comes only at the next connect.
    Rig rig(3, 3, TransportKind::TCP, 100 * MILLISECOND);
    const OwnCloseRun run = run_a_list_through_an_own_close(rig);
    EXPECT_EQ(rig.engine.counts().own_closes, 1U);
    EXPECT_EQ(run.active_at_its_end, std::optional<bool>{false});
    EXPECT_FALSE(rig.engine.scheduler().order_active(0));
}

TEST(EngineOrders, AListEndedAtACloseSendsNoMoreAndAQueuedOrderRunsOnce) {
    // The list's other writes are never sent; the queued order runs exactly
    // once after the reconnect (conformance test 41).
    Rig rig(3, 3, TransportKind::TCP, 100 * MILLISECOND);
    const OwnCloseRun run = run_a_list_through_an_own_close(rig);
    // Unit 3's order was queued, not started, when the close ended the list.
    ASSERT_EQ(run.queued_at_its_end, std::optional<std::size_t>{1});
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(end_of(rig, 1).value_or(OrderEnd{}).answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_EQ(end_of(rig, 3).value_or(OrderEnd{}).answer,
              of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.bus.value(3, 0, TARGET), 0x0777U);
    EXPECT_EQ(writes_to(rig, 1), 1);  // the list's first write alone
    EXPECT_EQ(writes_to(rig, 3), 3);  // the queued list's three writes, once
}

TEST(EngineOrders, AnOrderQueuedWhileNoReconnectComesIsCommFailAtItsExpiry) {
    // Conformance test 41's other half: the reconnect fails within the
    // expiry; nothing is sent.
    Rig rig(1, 2);
    rig.start();
    rig.bus.script_writes(1, {{WriteAnswer::SILENT, 0}});
    rig.transport.refuse_connects(100, MILLISECOND);
    rig.engine.add_order(rig.order(1, 0));
    rig.engine.add_order(rig.order(2, 1, 0x0777, 2 * SECOND));
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.host.ends[1].ticket, 2U);
    EXPECT_EQ(rig.host.ends[1].answer,
              of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_FALSE(rig.host.ends[1].sent);
    EXPECT_EQ(rig.bus.value(2, 0, TARGET), 0U);
}

// --- The deadline (8.7) ---------------------------------------------------

TEST(EngineOrders, TheDeadlineIsTheWriteTimeOutPlusItsPerValuePart) {
    // write_timeout 100 ms plus 50 ms per unit, one unit: an answer after
    // 120 ms is taken; never past the expiry. Reads wait 200 ms, so the
    // device stays RUNNING.
    Rig rig;
    rig.channel.devices[0].failure.timeout_ns = 200 * MILLISECOND;
    rig.channel.devices[0].failure.write_timeout_per_value_ns =
        50 * MILLISECOND;
    rig.transport.latency(1, 120 * MILLISECOND);
    rig.start();
    rig.engine.add_order(rig.order(1));
    rig.run_until(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    // An expiry 60 ms out cuts the same wait short.
    rig.engine.add_order(rig.order(2, 0, 0, 60 * MILLISECOND));
    rig.run_until(6 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
}

// --- D-283 (#147, DI 8.13.4): orders to a failing target wait in 3b -----

// Unit 1 reads register 0 (point 0) and register 150 (point 1) in the
// 200 ms group and has a write-only point 2 at register 60; output 0
// writes point 0 (it reads itself back), output 1 the write-only point 2
// (no feedback). On `kind`, with writes at least `write_interval_ns`
// apart, so that an order waits in the queue while the test reads whether
// it is held. With `neighbour`, a live unit 2 shares the line.
CompiledChannel held_rig_channel(TransportKind kind = TransportKind::TCP,
                                 std::int64_t write_interval_ns = 10 * SECOND,
                                 bool neighbour = false) {
    std::vector<DeviceSpec> specs{
        {.name = "d1",
         .unit_id = 1,
         .points = {
             {.first = 0, .group = 0},
             {.first = 150, .group = 0},
             {.first = 60, .group = std::nullopt, .access = Access::WO}}}};
    if (neighbour) {
        specs.push_back(
            {.name = "d2", .unit_id = 2, .points = adjacent(0, 1, 0)});
    }
    CompiledChannel channel = make_channel(specs, ReadRules{.max_units = 1});
    channel.transport = kind;
    channel.connection.reconnect_min_ns = SECOND;
    channel.connection.reconnect_max_ns = 8 * SECOND;
    for (CompiledDevice& each : channel.devices) {
        each.pacing.min_write_interval_ns = write_interval_ns;
        each.failure = FailureRules{.timeout_ns = 100 * MILLISECOND,
                                    .write_timeout_ns = 100 * MILLISECOND,
                                    .retries = 2,
                                    .demote_after = 200,
                                    .backoff_ns = SECOND,
                                    .backoff_max_ns = 4 * SECOND};
    }
    CompiledDevice& device = channel.devices[0];
    WriteList to_point = list_of_writes(1, 1);
    to_point.steps[0].first = 0;
    WriteList to_wo = list_of_writes(1, 1);
    to_wo.steps[0].first = 60;
    device.outputs.push_back(CompiledOutput{.name = "d1.out",
                                            .point = 0,
                                            .kind = OutputKind::SETPOINT,
                                            .value = to_point});
    device.outputs.push_back(CompiledOutput{.name = "d1.wo",
                                            .point = 2,
                                            .kind = OutputKind::SETPOINT,
                                            .value = to_wo});
    return channel;
}

// An order to output `output` of the held rig's device.
EngineOrder held_rig_order(const Rig& rig, std::uint64_t ticket,
                           std::uint32_t output) {
    EngineOrder order = rig.order(ticket, 0, 0x55);
    order.output = output;
    return order;
}

// Runs `rig` 10 ms at a time while `keep_on` holds, up to `limit_ns`.
template <typename KeepOn>
void run_while(Rig& rig, KeepOn keep_on, std::int64_t limit_ns) {
    while (keep_on() && rig.clock.monotonic_ns() < limit_ns) {
        rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
    }
}

// What `watch_dead_block` saw over its run.
struct DeadBlockSeen {
    bool counted = false;  // the unit's failure count above 0
    bool failing = false;  // request `dead` failing (3b)
    bool held = false;     // order 2 held
};

// Runs the held rig for `for_ns`, 10 ms at a time, and notes what it saw.
DeadBlockSeen watch_dead_block(Rig& rig, std::uint32_t dead,
                               std::int64_t for_ns) {
    DeadBlockSeen seen;
    const std::int64_t end = rig.clock.monotonic_ns() + for_ns;
    while (rig.clock.monotonic_ns() < end) {
        rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
        seen.counted =
            seen.counted || rig.engine.failures().failure_count(0) > 0;
        seen.failing = seen.failing || rig.engine.scheduler().failing(0, dead);
        seen.held = seen.held || rig.engine.scheduler().order_held(2);
    }
    return seen;
}

TEST(EngineOrders, AnOrderToTheLiveBlockOfADeviceWithADeadBlockIsNotHeld) {
    // D-283: a device with one dead block among live ones is not held. The
    // unit's failure count rises at each counted failure of the dead block
    // and falls at the next answer of the live one; the order's own point
    // (register 0, read back) never goes COMM_FAIL, so it is never held,
    // across the dead block's failures and retries.
    Rig rig(held_rig_channel());
    rig.start();
    rig.engine.add_order(held_rig_order(rig, 1, 0));  // starts the interval
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    rig.bus.silent_from(1, 150, 150);
    rig.engine.add_order(held_rig_order(rig, 2, 0));
    const ReadPlan& plan = rig.channel.devices[0].plan;
    const std::uint32_t dead = plan.requests[0].first == 150 ? 0U : 1U;
    const DeadBlockSeen seen = watch_dead_block(rig, dead, 8 * SECOND);
    EXPECT_FALSE(seen.held);
    EXPECT_TRUE(seen.counted);  // the window the count alone would have held
    EXPECT_TRUE(seen.failing);
    EXPECT_EQ(rig.engine.scheduler().pending_orders(), 1U);  // still waiting
}

TEST(EngineOrders, AnOrderToAWriteOnlyOutputOfADeadUnitIsHeld) {
    // D-283: a point never read (a `wo` output with no feedback) follows
    // its unit's failure count: above 0, the order waits in 3b.
    Rig rig(held_rig_channel());
    rig.start();
    rig.engine.add_order(held_rig_order(rig, 1, 1));
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    rig.bus.fault(1, SimBus::Fault::SILENT);
    run_while(
        rig, [&rig] { return rig.engine.failures().failure_count(0) == 0; },
        10 * SECOND);
    ASSERT_GT(rig.engine.failures().failure_count(0), 0U);
    rig.engine.add_order(held_rig_order(rig, 2, 1));
    rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
    EXPECT_TRUE(rig.engine.scheduler().order_held(2));
}

// The held rig with output 2: it writes point 0 (register 0) and reads
// back point 1 (register 150), its feedback.
CompiledChannel feedback_rig_channel() {
    CompiledChannel channel = held_rig_channel();
    WriteList to_point = list_of_writes(1, 1);
    to_point.steps[0].first = 0;
    channel.devices[0].outputs.push_back(
        CompiledOutput{.name = "d1.fb",
                       .point = 0,
                       .kind = OutputKind::SETPOINT,
                       .value = to_point,
                       .feedback_points = {1, 1},
                       .feedback_count = 1});
    return channel;
}

// Runs the feedback rig with registers `first` to `last` of unit 1 silent
// until point `dead` is COMM_FAIL, then queues an order to output 2 and
// watches it for 2 s: whether it was ever held, and whether it always was.
struct FeedbackHeld {
    bool comm_fail = false;
    bool ever = false;
    bool always = true;
};

FeedbackHeld feedback_held(std::uint32_t first, std::uint32_t last,
                           std::uint32_t dead) {
    FeedbackHeld out;
    Rig rig(feedback_rig_channel());
    rig.start();
    rig.engine.add_order(held_rig_order(rig, 1, 0));  // starts the interval
    if (!rig.run_until_writes(1, 2 * SECOND)) {
        return out;
    }
    rig.bus.silent_from(1, first, last);
    run_while(
        rig,
        [&rig, dead] {
            return !rig.tags.has_flag(0, dead, tag::QualityFlag::COMM_FAIL);
        },
        10 * SECOND);
    out.comm_fail = rig.tags.has_flag(0, dead, tag::QualityFlag::COMM_FAIL);
    rig.engine.add_order(held_rig_order(rig, 2, 2));
    // The hold is decided at the engine's next choice.
    rig.run_until(rig.clock.monotonic_ns() + 110 * MILLISECOND);
    const std::int64_t end = rig.clock.monotonic_ns() + 2 * SECOND;
    while (rig.clock.monotonic_ns() < end &&
           rig.engine.scheduler().pending_orders() > 0) {
        const bool held = rig.engine.scheduler().order_held(2);
        out.ever = out.ever || held;
        out.always = out.always && held;
        rig.run_until(rig.clock.monotonic_ns() + 10 * MILLISECOND);
    }
    return out;
}

TEST(EngineOrders, AnOrderIsHeldByItsFeedbackPointNotItsWrittenPoint) {
    // D-283, DI 8.13.4: an output with feedback is held when its feedback
    // point is COMM_FAIL, whatever its written point (the C++ review of
    // PR 392: deciding from the written point survived the tests).
    const FeedbackHeld dead_feedback = feedback_held(150, 150, 1);
    ASSERT_TRUE(dead_feedback.comm_fail);
    EXPECT_TRUE(dead_feedback.ever);
    EXPECT_TRUE(dead_feedback.always);
    // The reverse: the written point COMM_FAIL, the feedback point read.
    const FeedbackHeld dead_written = feedback_held(0, 0, 0);
    ASSERT_TRUE(dead_written.comm_fail);
    EXPECT_FALSE(dead_written.ever);
}

TEST(EngineOrders, AWriteToADeadUnitsReadBackOutputGoesAtTheHeadOf3b) {
    // D-283, DI 8.13.4: a write (a fail-safe write is one for the engine)
    // to an output whose own point is COMM_FAIL is held, and goes at the
    // head of 3b, ahead of the failing polls and within R x the largest
    // failing time-out plus its own write time-out of when it could go
    // (here 4 x 100 ms + 100 ms), while a live unit keeps the line busy.
    // On a serial line, where a silent unit closes no connection.
    constexpr std::int64_t INTERVAL = 2 * SECOND;
    Rig rig(held_rig_channel(TransportKind::SERIAL, INTERVAL, true));
    rig.start();
    rig.engine.add_order(held_rig_order(rig, 1, 0));
    ASSERT_TRUE(rig.run_until_writes(1, 2 * SECOND));
    rig.bus.fault(1, SimBus::Fault::SILENT);
    run_while(
        rig,
        [&rig] {
            return !rig.tags.has_flag(0, 0, tag::QualityFlag::COMM_FAIL);
        },
        10 * SECOND);
    ASSERT_TRUE(rig.tags.has_flag(0, 0, tag::QualityFlag::COMM_FAIL));
    const std::int64_t first = rig.writes().front().time_ns;
    ASSERT_LT(rig.clock.monotonic_ns(), first + INTERVAL);  // still paced
    rig.engine.add_order(held_rig_order(rig, 2, 0));
    // The hold is decided at the engine's next choice: after the request
    // in flight, at most one time-out.
    rig.run_until(rig.clock.monotonic_ns() + 110 * MILLISECOND);
    EXPECT_TRUE(rig.engine.scheduler().order_held(2));
    ASSERT_TRUE(rig.run_until_writes(2, first + INTERVAL + 2 * SECOND));
    const std::int64_t sent = rig.writes().back().time_ns;
    EXPECT_LE(
        sent - (first + INTERVAL),
        (Scheduler::FAILING_SHARE * 100 * MILLISECOND) + (100 * MILLISECOND));
}

// A write held in 3b to the silent unit of the held rig on TCP, kept
// waiting by the 5 s write interval a first write started, until the unit's
// time-outs close the connection (CONNECTING); `back` makes the unit answer
// again then. The rig runs until the write ended, or 40 s.
struct HeldAcrossAClose {
    std::size_t writes_before = 0;
    bool held = false;
    bool connecting = false;
};

HeldAcrossAClose hold_across_a_close(Rig& rig, bool back) {
    HeldAcrossAClose out;
    rig.start();
    rig.engine.add_order(held_rig_order(rig, 1, 0));  // starts the interval
    if (!rig.run_until_writes(1, 2 * SECOND) || rig.host.ends.size() != 1) {
        return out;
    }
    rig.bus.fault(1, SimBus::Fault::SILENT);
    run_while(
        rig,
        [&rig] {
            return !rig.tags.has_flag(0, 0, tag::QualityFlag::COMM_FAIL);
        },
        10 * SECOND);
    out.writes_before = rig.writes().size();
    EngineOrder order = rig.order(2, 0, 0x55, 30 * SECOND);
    order.output = 0;
    rig.engine.add_order(order);
    rig.run_until(rig.clock.monotonic_ns() + 110 * MILLISECOND);
    out.held = rig.engine.scheduler().order_held(2);
    run_while(
        rig,
        [&rig] {
            return rig.engine.failures().state(0) != DeviceStatus::CONNECTING &&
                   rig.host.ends.size() == 1;
        },
        20 * SECOND);
    out.connecting = rig.engine.failures().state(0) == DeviceStatus::CONNECTING;
    if (back) {
        rig.bus.fault(1, SimBus::Fault::NONE);
    }
    run_while(rig, [&rig] { return rig.host.ends.size() == 1; }, 40 * SECOND);
    return out;
}

TEST(EngineOrders, AWriteHeldToADeadUnitIsSentOnceAfterItsReconnect) {
    // D-283, DI 8.13.4: the 5 s bound holds on a connected line. A write
    // held in 3b whose unit's time-outs close the TCP connection waits
    // through CONNECTING under the reconnect and expiry rules as before
    // (7.3, conformance test 41): when the unit answers again within the
    // expiry, the write is sent once after the reconnect.
    Rig rig(held_rig_channel(TransportKind::TCP, 5 * SECOND));
    const HeldAcrossAClose run = hold_across_a_close(rig, true);
    EXPECT_TRUE(run.held);
    ASSERT_TRUE(run.connecting);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().ticket, 2U);
    EXPECT_EQ(rig.end().answer, of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.writes().size(), run.writes_before + 1);
}

TEST(EngineOrders, AWriteHeldToAUnitThatStaysDeadEndsUnsentAndIsReported) {
    // The other half: the unit stays silent. The connection reopens (the
    // peer accepts) but the device stays INITIALISING, which takes no
    // write (D-147): at its turn the write ends REJECTED with
    // DEVICE_UNAVAILABLE, unsent, before its expiry, and its issuer has the
    // end (a fail-safe write is repeated by 8.13.4). With no connection
    // before the expiry it ends COMM_FAIL at the expiry (conformance test
    // 41, AnOrderQueuedWhileNoReconnectComesIsCommFailAtItsExpiry).
    Rig rig(held_rig_channel(TransportKind::TCP, 5 * SECOND));
    const HeldAcrossAClose run = hold_across_a_close(rig, false);
    EXPECT_TRUE(run.held);
    ASSERT_TRUE(run.connecting);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.end().ticket, 2U);
    EXPECT_EQ(rig.end().answer,
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    EXPECT_FALSE(rig.end().sent);
    EXPECT_EQ(rig.writes().size(), run.writes_before);
    EXPECT_LT(rig.clock.monotonic_ns(), 30 * SECOND);  // before its expiry
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
