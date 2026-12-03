// The engine's side of a reload over the loopback (DI 3.2, 12; decision
// D-215): the connection and run-time objects kept by name, a reset device,
// demotion counts on a live and a reset row (the lead's B on #104), orders
// across the swap (the lead's B2), reordered devices and points, a
// reconnect, and the scheduler's timing (the lead's Q5).

#include "channel_builder.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint32_t TARGET = 50;
constexpr std::uint32_t NORMAL = 1;  // the 1 s group of default_groups

class Host final : public OrderHost {
public:
    std::vector<OrderEnd> ends;
    std::vector<std::uint64_t> claims;

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t /*device*/) const noexcept override {
        return 0;
    }
    SCADA_RT bool claim(std::uint64_t ticket) noexcept override {
        claims.push_back(ticket);
        return true;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        ends.push_back(end);
    }
};

// How the second configuration differs from the first.
struct Change {
    std::int64_t timeout_ns = 100 * MILLISECOND;  // of every device
    std::int64_t normal_period_ns = SECOND;
    bool swap_devices = false;  // d2 before d1
    bool swap_points = false;   // d1's points in the other order
    bool d2_enabled = true;
    std::int64_t max_age_ns = 0;  // of every point
    bool counter = false;         // d1's points count, holding a decrease
};

// Two devices d1 (unit 1) and d2 (unit 2), each with two points in the 1 s
// group at registers 0 and 1, and one setpoint output on point 0 writing
// register TARGET.
CompiledChannel channel_of(const Change& change = {}) {
    std::vector<CompiledPollGroup> groups = default_groups();
    groups[NORMAL].period_ns = change.normal_period_ns;
    std::vector<DeviceSpec> specs{
        {.name = "d1", .unit_id = 1, .points = adjacent(0, 2, NORMAL)},
        {.name = "d2",
         .unit_id = 2,
         .points = adjacent(0, 2, NORMAL),
         .enabled = change.d2_enabled}};
    if (change.swap_points) {
        std::swap(specs[0].points[0], specs[0].points[1]);
    }
    if (change.swap_devices) {
        std::swap(specs[0], specs[1]);
    }
    CompiledChannel channel =
        make_channel(specs, ReadRules{.max_units = 64}, {}, groups);
    channel.connection.reconnect_min_ns = SECOND;
    channel.connection.reconnect_max_ns = 8 * SECOND;
    for (CompiledDevice& device : channel.devices) {
        for (CompiledPoint& point : device.points) {
            point.rules.max_age_ns = change.max_age_ns;
            if (change.counter && device.name == "d1") {
                point.rules.counter =
                    CounterRule{.limit = 0xFFFF,
                                .on_decrease = CounterRule::OnDecrease::HOLD};
            }
        }
        if (change.swap_points && device.name == "d1") {
            // Keep each point's name with its register.
            std::swap(device.points[0].name, device.points[1].name);
        }
        device.failure = FailureRules{.timeout_ns = change.timeout_ns,
                                      .write_timeout_ns = 100 * MILLISECOND,
                                      .retries = 0,
                                      .demote_after = 3,
                                      .backoff_ns = SECOND,
                                      .backoff_max_ns = 4 * SECOND};
        WriteList list;
        list.size = 1;
        list.steps[0].unit_id = static_cast<std::uint8_t>(
            protocol_data<TestDevice>(*device.protocol).unit_id);
        list.steps[0].first = TARGET;
        list.steps[0].count = 1;
        // The output's target is the point at register 0, wherever it is.
        const std::uint32_t target =
            change.swap_points && device.name == "d1" ? 1U : 0U;
        device.outputs.push_back(CompiledOutput{.name = device.name + ".out",
                                                .point = target,
                                                .kind = OutputKind::SETPOINT,
                                                .value = list});
    }
    return channel;
}

std::vector<DeviceCaps> caps_of(const CompiledChannel& channel,
                                const FrameProtocol& protocol) {
    std::vector<DeviceCaps> caps;
    caps.reserve(channel.devices.size());
    for (const CompiledDevice& device : channel.devices) {
        caps.push_back(protocol.device_caps(device));
    }
    return caps;
}

SimBus bus_of() {
    SimBus bus;
    bus.map(1, 0, 0, 199);
    bus.map(2, 0, 0, 199);
    return bus;
}

// The carry of the two-device channel: by name, from `old` to `now`.
ChannelCarry carry_of(const CompiledChannel& old, const CompiledChannel& now,
                      bool reset_d1 = false) {
    ChannelCarry carry;
    carry.devices.reserve(now.devices.size());
    carry.device_to.assign(old.devices.size(), NOT_CARRIED);
    carry.outputs.resize(old.devices.size());
    for (std::uint32_t device = 0; device < now.devices.size(); ++device) {
        const CompiledDevice& compiled = now.devices[device];
        DeviceCarry each;
        for (std::uint32_t from = 0; from < old.devices.size(); ++from) {
            if (old.devices[from].name == compiled.name) {
                each.from = from;
            }
        }
        const CompiledDevice& before = old.devices[each.from];
        for (const CompiledPoint& point : compiled.points) {
            for (std::uint32_t from = 0; from < before.points.size(); ++from) {
                if (before.points[from].name == point.name) {
                    each.point_from.push_back(from);
                }
            }
        }
        each.reset = (reset_d1 && compiled.name == "d1") ||
                     before.enabled != compiled.enabled;
        carry.device_to[each.from] = device;
        carry.outputs[each.from] = {
            OutputMove{.device = device, .output = 0, .ends = each.reset}};
        carry.devices.push_back(std::move(each));
    }
    carry.group_from = {0, 1, 2};
    return carry;
}

struct Rig {
    explicit Rig(const Change& first = {})
        : old_channel(channel_of(first)),
          bus(bus_of()),
          transport(bus, clock, LATENCY),
          old_engine(std::make_unique<ChannelEngine>(old_channel, protocol,
                                                     transport, clock, tags)) {
        old_engine->set_order_host(host);
    }

    void start() {
        (void)run_engine(*old_engine, clock, 1500 * MILLISECOND);
        ASSERT_EQ(old_engine->failures().state(0), DeviceStatus::RUNNING);
        ASSERT_EQ(old_engine->failures().state(1), DeviceStatus::RUNNING);
    }

    // The engine of `change`, built as the main thread builds it, taken
    // over from the old one; `other` replaces the transport.
    ChannelEngine& reload(const Change& change, bool reset_d1 = false,
                          Transport* other = nullptr, bool reconnect = false) {
        new_channel = std::make_unique<CompiledChannel>(channel_of(change));
        const std::vector<DeviceCaps> caps = caps_of(*new_channel, protocol);
        new_engine = std::make_unique<ChannelEngine>(
            *new_channel, protocol, other != nullptr ? *other : transport,
            clock, tags, caps, false);
        EXPECT_TRUE(new_engine->status().ok());
        new_engine->set_order_host(host);
        ChannelCarry carry = carry_of(old_channel, *new_channel, reset_d1);
        carry.reconnect = reconnect;
        new_engine->take_over(*old_engine, carry);
        return *new_engine;
    }

    void run_new_until(std::int64_t end_ns) {
        (void)run_engine(*new_engine, clock, end_ns);
    }

    [[nodiscard]] std::vector<LoggedRequest> reads_of(
        std::uint8_t unit, std::int64_t from_ns) const {
        std::vector<LoggedRequest> out;
        for (const LoggedRequest& request : bus.log()) {
            if (!request.write && request.unit_id == unit &&
                request.time_ns >= from_ns) {
                out.push_back(request);
            }
        }
        return out;
    }

    [[nodiscard]] std::int64_t last_read_of(std::uint8_t unit) const {
        std::int64_t last = 0;
        for (const LoggedRequest& request : bus.log()) {
            if (!request.write && request.unit_id == unit) {
                last = std::max(last, request.time_ns);
            }
        }
        return last;
    }

    CompiledChannel old_channel;
    std::unique_ptr<CompiledChannel> new_channel;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    Host host;
    std::unique_ptr<ChannelEngine> old_engine;
    std::unique_ptr<ChannelEngine> new_engine;
};

// A live row: the connection, states and point values are kept; nothing
// is written NOT_INIT and no state is published again.
TEST(EngineCarry, ALiveRowKeepsTheConnectionAndTheState) {
    Rig rig;
    rig.start();
    const std::size_t states = rig.tags.states().size();
    const std::uint64_t epoch = rig.old_engine->failures().epoch(0);
    const ChannelEngine& engine = rig.reload({.timeout_ns = 300 * MILLISECOND});
    EXPECT_EQ(rig.transport.connects(), 1);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    EXPECT_EQ(engine.failures().epoch(0), epoch);
    EXPECT_EQ(rig.tags.states().size(), states);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, tag::QualityFlag::NOT_INIT));
    rig.run_new_until(4 * SECOND);
    EXPECT_EQ(rig.transport.connects(), 1);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, tag::QualityFlag::STALE));
}

// Q5: a group is next due at its last cycle's start plus its new period,
// so it does not run twice at the swap, and runs at the new rate after.
TEST(EngineCarry, AGroupIsDueItsLastStartPlusItsNewPeriod) {
    Rig rig;
    rig.start();
    const std::int64_t last = rig.last_read_of(1);
    const std::int64_t swap = rig.clock.monotonic_ns();
    ASSERT_LT(swap - last, SECOND);
    rig.reload({.normal_period_ns = 2 * SECOND});
    rig.run_new_until(last + 2 * SECOND - 10 * MILLISECOND);
    EXPECT_TRUE(rig.reads_of(1, swap).empty());
    rig.run_new_until(last + 2 * SECOND + 50 * MILLISECOND);
    EXPECT_EQ(rig.reads_of(1, swap).size(), 1U);
    rig.run_new_until(last + 4 * SECOND - 10 * MILLISECOND);
    EXPECT_EQ(rig.reads_of(1, swap).size(), 1U);
}

// Q5: no point goes STALE at the swap. Each point's `max_age` is 1.5 s at
// a 1 s period; the point states and group timing carried keep every read
// within it across a reload of another period.
TEST(EngineCarry, NoPointGoesStaleAtTheSwap) {
    const Change aged{.max_age_ns = 1500 * MILLISECOND};
    Rig rig(aged);
    rig.start();
    Change faster = aged;
    faster.normal_period_ns = 800 * MILLISECOND;
    rig.reload(faster);
    for (int tick = 0; tick < 40; ++tick) {
        rig.run_new_until(rig.clock.monotonic_ns() + 100 * MILLISECOND);
        for (std::uint32_t device = 0; device < 2; ++device) {
            for (std::uint32_t point = 0; point < 2; ++point) {
                ASSERT_FALSE(
                    rig.tags.has_flag(device, point, tag::QualityFlag::STALE))
                    << "device " << device << " point " << point << " at "
                    << rig.clock.monotonic_ns();
            }
        }
    }
}

// A point's state is taken by name (3.2): a counter's previous value is
// kept, so a decrease after the swap is held as before it.
TEST(EngineCarry, ACountersPreviousValueIsKept) {
    const Change counting{.counter = true};
    Rig rig(counting);
    rig.bus.set(1, 0, 0, 100);
    rig.start();
    ASSERT_EQ(rig.tags.point(0, 0).value, 100);
    Change slower = counting;
    slower.timeout_ns = 300 * MILLISECOND;
    rig.reload(slower);
    rig.bus.set(1, 0, 0, 50);
    rig.run_new_until(rig.clock.monotonic_ns() + 3 * SECOND);
    EXPECT_EQ(rig.tags.point(0, 0).value, 100);  // held, not 50
}

// A reset row: the device starts again, its points NOT_INIT, its epoch
// moved; the other device is untouched.
TEST(EngineCarry, AResetRowStartsTheDeviceAgain) {
    Rig rig;
    rig.start();
    const std::uint64_t epoch = rig.old_engine->failures().epoch(0);
    const std::uint64_t other = rig.old_engine->failures().epoch(1);
    const ChannelEngine& engine = rig.reload({}, true);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::INITIALISING);
    EXPECT_GT(engine.failures().epoch(0), epoch);
    EXPECT_TRUE(rig.tags.has_flag(0, 0, tag::QualityFlag::NOT_INIT));
    EXPECT_TRUE(rig.tags.has_flag(0, 1, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    EXPECT_EQ(engine.failures().epoch(1), other);
    EXPECT_FALSE(rig.tags.has_flag(1, 0, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(rig.transport.connects(), 1);
    rig.run_new_until(4 * SECOND);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    EXPECT_FALSE(rig.tags.has_flag(0, 0, tag::QualityFlag::NOT_INIT));
}

// The lead's B: a failure count is kept across a live row and reset by a
// reset row.
TEST(EngineCarry, AFailureCountIsKeptLiveAndResetByAReset) {
    for (const bool reset : {false, true}) {
        Rig rig;
        rig.start();
        rig.bus.silent_from(1, 0);  // d1 stops answering
        (void)run_engine(*rig.old_engine, rig.clock, 3200 * MILLISECOND);
        const std::uint32_t failed = rig.old_engine->failures().failures(0);
        ASSERT_GE(failed, 1U);
        ASSERT_LT(failed, 3U);  // not demoted yet
        const ChannelEngine& engine = rig.reload({}, reset);
        EXPECT_EQ(engine.failures().failures(0), reset ? 0U : failed)
            << (reset ? "reset" : "live");
    }
}

// Queues order 9 with raw value 125 to d1's output, not yet sent: the
// reload comes before the engine's next step.
void queue_order(Rig& rig) {
    rig.old_engine->add_order(
        EngineOrder{.ticket = 9,
                    .expiry_ns = rig.clock.monotonic_ns() + 30 * SECOND,
                    // The host's epoch (D-181), which this host keeps 0.
                    .epoch = 0,
                    .pattern = 125,
                    .device = 0,
                    .width = 16});
    ASSERT_EQ(rig.old_engine->orders(), 1U);
}

// The writes of raw value 125, each checked to go to unit 1 (d1's).
std::size_t writes_of_125(const SimBus& bus) {
    std::size_t written = 0;
    for (const LoggedRequest& request : bus.log()) {
        if (request.write && request.value == 125U) {
            ++written;
            EXPECT_EQ(request.unit_id, 1U);
        }
    }
    return written;
}

// The lead's B2: an order queued under the old configuration whose output
// ends is answered ABORTED NOT_STARTED and never written.
TEST(EngineCarry, AQueuedOrderWhoseOutputEndsIsAbortedNotStarted) {
    Rig rig;
    rig.start();
    queue_order(rig);
    const ChannelEngine& engine = rig.reload({.swap_devices = true}, true);
    EXPECT_EQ(rig.old_engine->orders(), 0U);
    EXPECT_EQ(engine.orders(), 0U);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(rig.host.ends[0].answer.reason, Reason::NOT_STARTED);
    EXPECT_FALSE(rig.host.ends[0].sent);
    rig.run_new_until(rig.clock.monotonic_ns() + 5 * SECOND);
    EXPECT_EQ(writes_of_125(rig.bus), 0U);
}

// One whose output is kept is written once, at its output's new place (d1
// is device 1 after the reload).
TEST(EngineCarry, AQueuedOrderWhoseOutputIsKeptMovesWithIt) {
    Rig rig;
    rig.start();
    queue_order(rig);
    const ChannelEngine& engine = rig.reload({.swap_devices = true});
    EXPECT_EQ(rig.old_engine->orders(), 0U);
    EXPECT_TRUE(rig.host.ends.empty());
    EXPECT_EQ(engine.orders(), 1U);
    rig.run_new_until(rig.clock.monotonic_ns() + 5 * SECOND);
    EXPECT_EQ(writes_of_125(rig.bus), 1U);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_OK);
}

// Reordered devices and points: each takes its own state by name.
TEST(EngineCarry, ReorderedDevicesAndPointsKeepTheirOwnState) {
    Rig rig;
    rig.start();
    rig.bus.silent_from(2, 0);  // d2 fails: its count tells it apart
    (void)run_engine(*rig.old_engine, rig.clock, 3200 * MILLISECOND);
    const std::uint32_t failed = rig.old_engine->failures().failures(1);
    ASSERT_GE(failed, 1U);
    const ChannelEngine& engine =
        rig.reload({.swap_devices = true, .swap_points = true});
    // d2 is device 0 now, d1 device 1.
    EXPECT_EQ(engine.failures().failures(0), failed);
    EXPECT_EQ(engine.failures().failures(1), 0U);
    EXPECT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    EXPECT_EQ(rig.transport.connects(), 1);
}

// A disabled device: `state` 0 and its points NOT_INIT.
TEST(EngineCarry, ADisabledDeviceIsDisabledWithItsPointsNotInit) {
    Rig rig;
    rig.start();
    const ChannelEngine& engine = rig.reload({.d2_enabled = false});
    EXPECT_EQ(engine.failures().state(1), DeviceStatus::DISABLED);
    EXPECT_TRUE(rig.tags.has_flag(1, 0, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(rig.tags.states().back(), (std::pair<std::uint32_t, DeviceStatus>{
                                            1, DeviceStatus::DISABLED}));
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
}

// A reconnect: the old connection is closed in order, never reset, and the
// new transport is connected at once.
TEST(EngineCarry, AReconnectClosesInOrderAndConnectsAtOnce) {
    Rig rig;
    rig.start();
    SimBus other_bus = bus_of();
    SimTransport other(other_bus, rig.clock, LATENCY);
    const std::int64_t swap = rig.clock.monotonic_ns();
    const ChannelEngine& engine = rig.reload({}, false, &other, true);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    rig.run_new_until(swap + 50 * MILLISECOND);
    EXPECT_EQ(other.connects(), 1);
    EXPECT_EQ(rig.transport.connects(), 1);
    rig.run_new_until(swap + 3 * SECOND);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    EXPECT_FALSE(other_bus.log().empty());
    EXPECT_TRUE(std::all_of(rig.bus.log().begin(), rig.bus.log().end(),
                            [swap](const LoggedRequest& request) {
                                return request.time_ns < swap + MILLISECOND;
                            }));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
