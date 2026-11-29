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
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/tag/scada_tag.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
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

// The worker's side, recorded: every claim and end, the epochs it gives,
// and whether a claim succeeds.
class Host final : public OrderHost {
public:
    std::map<std::uint32_t, std::uint64_t> epochs;
    std::vector<std::uint64_t> claims;
    std::vector<OrderEnd> ends;
    bool grant = true;

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override {
        const auto found = epochs.find(device);
        return found == epochs.end() ? 0 : found->second;
    }
    SCADA_RT bool claim(std::uint64_t ticket) noexcept override {
        claims.push_back(ticket);
        return grant;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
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
                                     std::int64_t write_interval_ns) {
    std::vector<DeviceSpec> specs;
    for (std::uint8_t unit = 1; unit <= units; ++unit) {
        specs.push_back({.name = "d" + std::to_string(unit),
                         .unit_id = unit,
                         .points = adjacent(0, 1, 0)});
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
                 std::int64_t write_interval_ns = 0)
        : channel(channel_with_outputs(units, steps, kind, write_interval_ns)),
          bus(bus_of(units)),
          transport(bus, clock, LATENCY),
          engine(channel, protocol, transport, clock, tags) {
        engine.set_order_host(host);
    }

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
        {WriteAnswer::BUSY, of(SCADA_RESULT_REJECTED, Reason::BUSY)},
        {WriteAnswer::REFUSED,
         of(SCADA_RESULT_REJECTED, Reason::REJECTED_LOCAL, 22)},
        {WriteAnswer::SILENT, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE)},
        {WriteAnswer::GARBAGE, of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE)},
        {WriteAnswer::UNREACHABLE,
         of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL)},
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

TEST(EngineOrders, AChainOnAnotherUnitInterruptedByAnOrderPublishesNothing) {
    // #104, the 6b precondition; D-180: device 0 (unit 1) reads a point and
    // its companion in two chained requests; an order to device 1 (unit 2)
    // goes between them. Nothing read before the write is published after
    // it: the chain is read again, and its next publication has the value
    // the device holds after the write.
    CompiledChannel channel = make_channel(
        {{.name = "a",
          .unit_id = 1,
          .points = {{.first = 0, .companions = {1}}, {.first = 100}}},
         {.name = "b", .unit_id = 2, .points = adjacent(0, 1, 0)}},
        ReadRules{.max_units = 4});
    channel.devices[1].outputs.push_back(CompiledOutput{
        .name = "b.out", .point = 0, .value = list_of_writes(2, 1)});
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

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
