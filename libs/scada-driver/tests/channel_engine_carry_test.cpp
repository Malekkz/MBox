// The engine's side of a reload over the loopback (DI 3.2, 12; decision
// D-216), driven as the driver drives it: two configurations compiled from
// their files, `reload_plan`, `channel_carry`, then `take_over`. The
// connection and run-time objects kept by name, a reset device, demotion
// counts on a live and a reset row (the lead's B on #104), each reason an
// order is aborted (the lead's B2) with the others absent, reordered
// devices, points and poll groups, a reconnect, pacing, cycles and
// read-backs, the scheduler's timing (the lead's Q5), and the take-over's
// refusals (the committee on PR 267).

#include "../src/command_link.h"
#include "../src/worker.h"
#include "channel_builder.h"
#include "compile_fixture.h"
#include "loopback.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"
#include "scada/driver/reload.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint8_t HOLDING = 3;  // the test protocol's holding space

class Host final : public OrderHost {
public:
    std::vector<OrderEnd> ends;

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t /*device*/) const noexcept override {
        return 0;
    }
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
    }
    SCADA_RT bool claim(std::uint64_t /*ticket*/) noexcept override {
        return true;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        ends.push_back(end);
    }
};

// What the file says; each test changes what its row needs.
struct Change {
    std::string timeout = "100ms";  // of every device: a live row
    std::string normal = "1s";      // the normal group's period: live
    bool swap_groups = false;       // the poll groups in another order
    bool swap_devices = false;      // d2 before d1
    bool swap_points = false;       // d1's p1 before p0
    bool d2_enabled = true;
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
    std::string max_age{};               // of every point: live
    bool counter = false;                // d1.p1 counts, holding a decrease
    bool d1_p1_string = false;           // d1.p1 a STRING of 2 bytes
    std::string d1_divide = "10";        // d1.p0's gain: d1_sp's own row
    std::string d1_p1_register = "1";    // an address: d1's reset row
    std::string d1_p1_group = "normal";  // a poll group: a re-plan, live
    std::string max_pending = "16";      // c1's reset row: a reconnect
    std::string pacing = "0s";           // `min_request_interval`: live
    std::string device_pacing = "0s";    // the devices' own: live
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
    std::string d1_sp_extra{};   // d1_sp's own keys
    std::string d1_bit_order{};  // a device key: d1's reset row
    // NOLINTEND(readability-redundant-member-init)
    bool d2_sp = true;  // d2's output exists
};

std::string groups_of(const Change& change) {
    const std::string fast = "fast: { period: 200ms, priority: 1 }";
    const std::string normal =
        "normal: { period: " + change.normal + ", priority: 2 }";
    const std::string slow = "slow: { period: 10s, priority: 3 }";
    return change.swap_groups ? normal + ", " + fast + ", " + slow
                              : fast + ", " + normal + ", " + slow;
}

std::string device_of(const Change& change, const std::string& name, int unit) {
    const bool first = name == "d1";
    const std::string age =
        change.max_age.empty() ? "" : ", max_age: " + change.max_age;
    const std::string first_point =
        "          - { name: p0, access: rw, storage: volatile, "
        "scale: { divide_by: " +
        (first ? change.d1_divide : std::string("10")) +
        " }, address: { table: holding, register: 0, type: "
        "int16 }" +
        age + " }\n";
    const std::string second_point =
        "          - { name: p1, address: { table: holding, register: " +
        (first ? change.d1_p1_register : std::string("1")) +
        (first && change.d1_p1_string ? ", type: string, length: 2 }"
                                      : ", type: uint16 }") +
        ", poll_group: " +
        (first ? change.d1_p1_group : std::string("normal")) + age +
        (first && change.counter
             ? ", kind: counter, counter: { limit: 65535, on_decrease: hold }"
             : "") +
        " }\n";
    std::string text = "      - name: " + name + "\n" +
                       "        unit_id: " + std::to_string(unit) + "\n" +
                       "        timeout: " + change.timeout + "\n" +
                       "        min_request_interval: " + change.device_pacing +
                       "\n" +
                       "        retries: 0\n"
                       "        demote_after: 3\n"
                       "        backoff: 1s\n"
                       "        backoff_max: 4s\n";
    if (first && !change.d1_bit_order.empty()) {
        text += "        bit_order: " + change.d1_bit_order + "\n";
    }
    if (!first && !change.d2_enabled) {
        text += "        enabled: false\n";
    }
    text += "        points:\n";
    text += first && change.swap_points ? second_point + first_point
                                        : first_point + second_point;
    return text;
}

std::string yaml_of(const Change& change) {
    const std::string first = device_of(change, "d1", 1);
    const std::string second = device_of(change, "d2", 2);
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, max_pending_writes: " +
        change.max_pending + ", min_request_interval: " + change.pacing +
        ", poll_groups: { " + groups_of(change) +
        " } }\n"
        "    devices:\n" +
        (change.swap_devices ? second + first : first + second) +
        "outputs:\n"
        "  - { name: d1_sp, area: a, safe_state: hold, kind: setpoint, "
        "target: d1.p0, no_feedback: true" +
        change.d1_sp_extra + " }\n";
    if (change.d2_sp) {
        text +=
            "  - { name: d2_sp, area: a, safe_state: hold, kind: setpoint, "
            "target: d2.p0, no_feedback: true }\n";
    }
    return text;
}

// What the compile cannot give from this file; applied to both
// configurations alike, so that no row sees it.
using Shape = std::function<void(CompiledConfig&)>;

CompiledConfig compiled_of(const Change& change, const Shape& shape) {
    Compiled out = compile_yaml(yaml_of(change));
    EXPECT_TRUE(out.status.ok()) << joined(out.errors);
    if (shape) {
        shape(out.config);
    }
    return std::move(out.config);
}

SimBus bus_of() {
    SimBus bus;
    bus.map(1, HOLDING, 0, 199);
    bus.map(2, HOLDING, 0, 199);
    return bus;
}

std::uint32_t device_named(const CompiledChannel& channel,
                           const std::string& name) {
    for (std::uint32_t index = 0; index < channel.devices.size(); ++index) {
        if (channel.devices[index].name == name) {
            return index;
        }
    }
    ADD_FAILURE() << "no device " << name;
    return 0;
}

std::uint32_t point_named(const CompiledDevice& device,
                          const std::string& name) {
    for (std::uint32_t index = 0; index < device.points.size(); ++index) {
        if (device.points[index].name == name) {
            return index;
        }
    }
    ADD_FAILURE() << "no point " << name;
    return 0;
}

struct Rig {
    explicit Rig(const Change& first = {}, Shape shaped = {})
        : shape(std::move(shaped)),
          old_config(compiled_of(first, shape)),
          bus(bus_of()),
          transport(bus, clock, LATENCY),
          old_engine(std::make_unique<ChannelEngine>(old_channel(), protocol,
                                                     transport, clock, tags)) {
        EXPECT_TRUE(old_engine->status().ok());
        old_engine->set_order_host(host);
    }

    [[nodiscard]] const CompiledChannel& old_channel() const {
        return old_config.channels[0];
    }
    [[nodiscard]] const CompiledChannel& new_channel() const {
        return new_config->channels[0];
    }

    void start() {
        (void)run_engine(*old_engine, clock, 1500 * MILLISECOND);
        ASSERT_EQ(old_engine->failures().state(0), DeviceStatus::RUNNING);
        ASSERT_EQ(old_engine->failures().state(1), DeviceStatus::RUNNING);
    }

    // The plan of `change` against the running configuration.
    ReloadPlan plan_of(const Change& change) {
        new_config =
            std::make_unique<CompiledConfig>(compiled_of(change, shape));
        Result<ReloadPlan> made = reload_plan(old_config, *new_config);
        EXPECT_TRUE(made.ok());
        return made.ok() ? std::move(made).value() : ReloadPlan{};
    }

    // The engine of `change`, built as the main thread builds it with
    // `publish` false, on `other` when given, and its take-over of the
    // running engine through the plan; `taken` says whether it took over.
    ChannelEngine& reload(const Change& change, Transport* other = nullptr) {
        prepare(change, other);
        take();
        return *new_engine;
    }

    // `reload`'s two halves: the main thread builds the engine, which the
    // worker takes over at a later boundary.
    void prepare(const Change& change, Transport* other = nullptr) {
        other_transport = other;
        plan = plan_of(change);
        EXPECT_FALSE(plan.refusal.has_value()) << plan.refusal.value_or("");
        Result<ChannelCarry> made =
            channel_carry(plan, 0, old_channel(), new_channel());
        EXPECT_TRUE(made.ok());
        carry = made.ok() ? std::move(made).value() : ChannelCarry{};
        std::vector<DeviceCaps> caps;
        for (const CompiledDevice& device : new_channel().devices) {
            caps.push_back(protocol.device_caps(device));
        }
        new_engine = std::make_unique<ChannelEngine>(
            new_channel(), protocol, other != nullptr ? *other : transport,
            clock, tags, caps, false);
        EXPECT_TRUE(new_engine->status().ok());
        new_engine->set_order_host(host);
    }
    // The worker's take-over, then what its host does after a reconnect:
    // the old transport closed in order, off the worker's loop (D-218).
    void take() {
        taken = new_engine->take_over(*old_engine, carry);
        closes_at_take =
            transport.orderly_closes() + transport.abortive_closes();
        if (taken && other_transport != nullptr) {
            transport.close(false);
        }
    }

    void run_new_until(std::int64_t end_ns) {
        (void)run_engine(*new_engine, clock, end_ns);
    }

    // The order of ticket 9 with raw value 125 to d1's output, not yet sent:
    // the reload comes before the engine's next step.
    void queue_order() const {
        old_engine->add_order(
            EngineOrder{.ticket = 9,
                        .expiry_ns = clock.monotonic_ns() + 30 * SECOND,
                        .epoch = 0,  // this host's (D-181)
                        .pattern = 125,
                        .device = device_named(old_channel(), "d1"),
                        .width = 16});
        ASSERT_EQ(old_engine->orders(), 1U);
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

    // The writes of raw value 125, each checked to go to unit 1 (d1's).
    [[nodiscard]] std::size_t writes_of_125() const {
        std::size_t written = 0;
        for (const LoggedRequest& request : bus.log()) {
            if (request.write && request.value == 125U) {
                ++written;
                EXPECT_EQ(request.unit_id, 1U);
            }
        }
        return written;
    }

    // The order's one end was ABORTED NOT_STARTED with nothing sent, and
    // nothing of it reaches the device.
    void expect_aborted() {
        expect_aborted_end();
        run_new_until(clock.monotonic_ns() + 5 * SECOND);
        EXPECT_EQ(writes_of_125(), 0U);
        EXPECT_EQ(host.ends.size(), 1U);
    }
    void expect_aborted_end() const {
        EXPECT_EQ(old_engine->orders(), 0U);
        EXPECT_EQ(new_engine->orders(), 0U);
        expect_one_abort();
    }
    void expect_one_abort() const {
        ASSERT_EQ(host.ends.size(), 1U);
        EXPECT_EQ(host.ends[0].ticket, 9U);
        EXPECT_EQ(host.ends[0].answer.status, SCADA_RESULT_ABORTED);
        EXPECT_EQ(host.ends[0].answer.reason, Reason::NOT_STARTED);
        EXPECT_FALSE(host.ends[0].sent);
    }

    Shape shape;
    CompiledConfig old_config;
    std::unique_ptr<CompiledConfig> new_config;
    ReloadPlan plan;
    ChannelCarry carry;
    bool taken = false;
    // The transport of the reload, when another; the old transport's closes
    // when the take-over returned (it closes none itself).
    Transport* other_transport = nullptr;
    int closes_at_take = 0;
    SimBus bus;
    SimClock clock;
    SimTransport transport;
    RecordingTags tags;
    TestProtocol protocol;
    Host host;
    std::unique_ptr<ChannelEngine> old_engine;
    std::unique_ptr<ChannelEngine> new_engine;
};

// --- Live rows -----------------------------------------------------------

// A live row: the connection, states and point values are kept; nothing
// is written NOT_INIT and no state is published again.
TEST(EngineCarry, ALiveRowKeepsTheConnectionAndTheState) {
    Rig rig;
    rig.start();
    const std::size_t states = rig.tags.states().size();
    const std::uint64_t epoch = rig.old_engine->failures().epoch(0);
    const ChannelEngine& engine = rig.reload({.timeout = "300ms"});
    ASSERT_TRUE(rig.taken);
    EXPECT_TRUE(rig.plan.channels[0].devices[0].live);
    EXPECT_FALSE(rig.plan.channels[0].devices[0].reset);
    EXPECT_EQ(rig.transport.connects(), 1);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(rig.transport.orderly_closes(), 0);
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
    rig.reload({.normal = "2s"});
    ASSERT_TRUE(rig.taken);
    rig.run_new_until(last + 2 * SECOND - 10 * MILLISECOND);
    EXPECT_TRUE(rig.reads_of(1, swap).empty());
    rig.run_new_until(last + 2 * SECOND + 50 * MILLISECOND);
    EXPECT_FALSE(rig.reads_of(1, swap).empty());
    const std::size_t one_cycle = rig.reads_of(1, swap).size();
    rig.run_new_until(last + 4 * SECOND - 10 * MILLISECOND);
    EXPECT_EQ(rig.reads_of(1, swap).size(), one_cycle);
}

// Groups follow their names: written in another order, the normal group
// keeps its own timing, not the slow group's of its old place.
TEST(EngineCarry, PollGroupsAreMatchedByName) {
    Rig rig;
    rig.start();
    const std::int64_t last = rig.last_read_of(1);
    const std::int64_t swap = rig.clock.monotonic_ns();
    rig.reload({.swap_groups = true});
    ASSERT_TRUE(rig.taken);
    ASSERT_NE(rig.new_channel().poll_groups[0].name,
              rig.old_channel().poll_groups[0].name);
    rig.run_new_until(last + SECOND - 10 * MILLISECOND);
    EXPECT_TRUE(rig.reads_of(1, swap).empty());
    rig.run_new_until(last + SECOND + 50 * MILLISECOND);
    EXPECT_FALSE(rig.reads_of(1, swap).empty());
}

// Q5: no point goes STALE at the swap. Each point's `max_age` is 1.5 s at
// a 1 s period; the point states and group timing carried keep every read
// within it across a reload of another period.
TEST(EngineCarry, NoPointGoesStaleAtTheSwap) {
    const Change aged{.max_age = "1500ms"};
    Rig rig(aged);
    rig.start();
    Change faster = aged;
    faster.normal = "800ms";
    rig.reload(faster);
    ASSERT_TRUE(rig.taken);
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
// kept, so a decrease after the swap is held as before it, also when the
// points are written in another order.
void counter_kept(bool swap) {
    {
        const Change counting{.counter = true};
        Rig rig(counting);
        rig.bus.set(1, HOLDING, 1, 100);
        rig.start();
        ASSERT_EQ(rig.tags.point(0, 1).value, 100);
        Change slower = counting;
        slower.timeout = "300ms";
        slower.swap_points = swap;
        rig.reload(slower);
        ASSERT_TRUE(rig.taken);
        const std::uint32_t index =
            point_named(rig.new_channel().devices[0], "p1");
        ASSERT_EQ(index, swap ? 0U : 1U);
        rig.bus.set(1, HOLDING, 1, 50);
        rig.run_new_until(rig.clock.monotonic_ns() + 3 * SECOND);
        EXPECT_EQ(rig.tags.point(0, index).value, 100)  // held, not 50
            << (swap ? "swapped" : "in order");
    }
}

// A STRING point's text is copied into the new engine's own room (#400):
// published again after the old engine is gone, it is the text read before
// the swap, not an empty one or the freed block of the old engine.
TEST(EngineCarry, AStringsTextIsCopiedIntoTheNewEngine) {
    const Change texts{.d1_p1_string = true};
    Rig rig(texts);
    rig.bus.set(1, HOLDING, 1, 0x4142);  // "AB"
    rig.start();
    ASSERT_EQ(rig.tags.text(0, 1), "AB");
    Change slower = texts;
    slower.timeout = "300ms";
    rig.reload(slower);
    ASSERT_TRUE(rig.taken);
    rig.old_engine.reset();
    const int writes = rig.tags.point(0, 1).writes;
    rig.transport.latency(1, 10 * SECOND);  // d1 answers no more
    rig.run_new_until(rig.clock.monotonic_ns() + 10 * SECOND);
    ASSERT_GT(rig.tags.point(0, 1).writes, writes);
    EXPECT_EQ(rig.tags.point(0, 1).quality, tag::Quality::BAD);
    EXPECT_EQ(rig.tags.text(0, 1), "AB");
}

// A reset device keeps no point state (the committee's E3 on PR 267): its
// counter moved to another register starts again there, and the first
// value read is not held against the old register's last value.
TEST(EngineCarry, AResetDevicesCounterStartsAgain) {
    const Change counting{.counter = true};
    Rig rig(counting);
    rig.bus.set(1, HOLDING, 1, 100);
    rig.bus.set(1, HOLDING, 7, 50);
    rig.start();
    ASSERT_EQ(rig.tags.point(0, 1).value, 100);
    Change moved = counting;
    moved.d1_p1_register = "7";  // d1's reset row
    rig.reload(moved);
    ASSERT_TRUE(rig.taken);
    ASSERT_TRUE(rig.plan.channels[0].devices[0].reset);
    rig.run_new_until(rig.clock.monotonic_ns() + 3 * SECOND);
    EXPECT_EQ(rig.tags.point(0, 1).value, 50);  // not held at 100
}

TEST(EngineCarry, ACountersPreviousValueIsKeptByName) {
    counter_kept(false);
    counter_kept(true);
}

// Pacing is kept, the channel's and each unit's: the first request after
// the swap keeps `min_request_interval` from the last one before it.
// Steps the running engine until it reads `unit` once more.
void step_until_a_read_of(Rig& rig, std::uint8_t unit) {
    const std::size_t before = rig.reads_of(unit, 0).size();
    for (int step = 0; step < 200 && rig.reads_of(unit, 0).size() == before;
         ++step) {
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.old_engine->step()));
    }
}

// The time of the first request after `last`, to `unit` only when
// `device`; 0 for none.
std::int64_t first_request_after(const Rig& rig, std::int64_t last, bool device,
                                 std::uint8_t unit) {
    for (const LoggedRequest& request : rig.bus.log()) {
        if (request.time_ns > last && (!device || request.unit_id == unit)) {
            return request.time_ns;
        }
    }
    return 0;
}

void pacing_kept(bool device) {
    {
        Change paced;
        (device ? paced.device_pacing : paced.pacing) = "400ms";
        Rig rig(paced);
        rig.start();
        const std::uint8_t unit = 1;
        Change again = paced;
        again.timeout = "300ms";
        // The normal group due at once: only the pacing holds the next read.
        again.normal = "10ms";
        // Built before the last request, as the main thread builds it.
        rig.prepare(again);
        step_until_a_read_of(rig, unit);
        const std::int64_t last =
            device ? rig.last_read_of(unit)
                   : std::max(rig.last_read_of(1), rig.last_read_of(2));
        rig.take();
        ASSERT_TRUE(rig.taken);
        rig.run_new_until(last + 2 * SECOND);
        const std::int64_t next = first_request_after(rig, last, device, unit);
        ASSERT_NE(next, 0);
        EXPECT_GE(next, last + 400 * MILLISECOND)
            << (device ? "the unit's" : "the channel's");
    }
}

TEST(EngineCarry, PacingIsKept) {
    pacing_kept(false);
    pacing_kept(true);
}

// --- Reset rows ----------------------------------------------------------

// A reset row: the device starts again, its points NOT_INIT, its epoch
// moved past the old one; the other device is untouched.
TEST(EngineCarry, AResetRowStartsTheDeviceAgain) {
    Rig rig;
    rig.start();
    const std::uint64_t epoch = rig.old_engine->failures().epoch(0);
    const std::uint64_t other = rig.old_engine->failures().epoch(1);
    const ChannelEngine& engine = rig.reload({.d1_p1_register = "7"});
    ASSERT_TRUE(rig.taken);
    ASSERT_TRUE(rig.plan.channels[0].devices[0].reset);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::INITIALISING);
    // Past the old run's (D-181), then moved again by its INITIALISING.
    EXPECT_EQ(engine.failures().epoch(0), epoch + 2);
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
void failure_count(bool reset) {
    {
        Rig rig;
        rig.start();
        rig.bus.silent_from(1, 0);  // d1 stops answering
        (void)run_engine(*rig.old_engine, rig.clock, 3200 * MILLISECOND);
        const std::uint32_t failed = rig.old_engine->failures().failures(0);
        ASSERT_GE(failed, 1U);
        ASSERT_LT(failed, 3U);  // not demoted yet
        const ChannelEngine& engine = rig.reload(
            reset ? Change{.d1_p1_register = "7"} : Change{.timeout = "90ms"});
        ASSERT_TRUE(rig.taken);
        EXPECT_EQ(engine.failures().failures(0), reset ? 0U : failed)
            << (reset ? "reset" : "live");
    }
}

TEST(EngineCarry, AFailureCountIsKeptLiveAndResetByAReset) {
    failure_count(false);
    failure_count(true);
}

// DI 11.3 (0.19, D-278): a live reload keeps a refusing device REFUSING and
// its episode open: no second "device refusing service" from the new
// engine (the C++ review of PR 380).
TEST(EngineCarry, ALiveReloadOfARefusingDeviceLogsNoSecondRefusal) {
    Rig rig;
    rig.start();
    const std::uint32_t refusing = device_named(rig.old_channel(), "d1");
    rig.bus.fault(1, SimBus::Fault::REFUSES_SERVICE);
    (void)run_engine(*rig.old_engine, rig.clock, 13 * SECOND);
    ASSERT_EQ(rig.old_engine->failures().state(refusing),
              DeviceStatus::REFUSING);
    EventRecord record;
    ASSERT_TRUE(
        rig.old_engine->take_event(refusing, DeviceEvent::REFUSING, record));
    ChannelEngine& engine = rig.reload({.timeout = "300ms"});
    ASSERT_TRUE(rig.taken);
    rig.run_new_until(16 * SECOND);
    EXPECT_EQ(engine.failures().state(refusing), DeviceStatus::REFUSING);
    EXPECT_FALSE(engine.take_event(refusing, DeviceEvent::REFUSING, record));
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
    ASSERT_TRUE(rig.taken);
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
    ASSERT_TRUE(rig.taken);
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
    const ChannelEngine& engine = rig.reload({.max_pending = "8"}, &other);
    ASSERT_TRUE(rig.taken);
    ASSERT_TRUE(rig.plan.channels[0].reconnect);
    // The take-over makes no system call: its host closes the old one.
    EXPECT_EQ(rig.closes_at_take, 0);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(rig.transport.orderly_closes(), 1);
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

// The committee's S2: a reconnect closes the old transport in order also
// while it is not connected (a connect refused, its back-off running), so
// that nothing of it is left behind.
TEST(EngineCarry, AReconnectClosesAnOldTransportThatIsNotConnected) {
    Rig rig;
    rig.transport.refuse_connects(100, MILLISECOND);
    (void)run_engine(*rig.old_engine, rig.clock, 500 * MILLISECOND);
    ASSERT_EQ(rig.old_engine->failures().state(0), DeviceStatus::CONNECTING);
    SimBus other_bus = bus_of();
    SimTransport other(other_bus, rig.clock, LATENCY);
    const std::int64_t swap = rig.clock.monotonic_ns();
    rig.reload({.max_pending = "8"}, &other);
    ASSERT_TRUE(rig.taken);
    EXPECT_EQ(rig.transport.orderly_closes(), 1);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    // The new endpoint is connected at once, not after the old one's
    // back-off.
    rig.run_new_until(swap + 50 * MILLISECOND);
    EXPECT_EQ(other.connects(), 1);
}

// --- A connection kept across a generation change (D-226) ---------------

// Steps `engine` until one more request reached the bus.
void step_one_exchange(ChannelEngine& engine, SimClock& clock,
                       const SimBus& bus) {
    const std::size_t before = bus.log().size();
    for (int steps = 0; steps < 1000 && bus.log().size() == before; ++steps) {
        const std::int64_t next = engine.step();
        clock.advance_to(std::max(next, clock.monotonic_ns()));
    }
    ASSERT_GT(bus.log().size(), before);
}

// The rule's every part, at a boundary of the running engine: answered,
// idle; a time-out, a read given up, bytes of a later frame held: not.
TEST(KeptConnection, AnAnsweredLastExchangeIsIdle) {
    Rig rig;
    rig.start();
    EXPECT_TRUE(rig.old_engine->idle_connection());
}

TEST(KeptConnection, ATimedOutLastRequestIsNotIdle) {
    Rig rig;
    rig.start();
    rig.bus.fault(1, SimBus::Fault::SILENT);
    rig.bus.fault(2, SimBus::Fault::SILENT);
    step_one_exchange(*rig.old_engine, rig.clock, rig.bus);
    ASSERT_TRUE(rig.old_engine->connected());
    EXPECT_FALSE(rig.old_engine->idle_connection());
    // An answer after it closes the exchange: idle again.
    rig.bus.fault(1, SimBus::Fault::NONE);
    rig.bus.fault(2, SimBus::Fault::NONE);
    step_one_exchange(*rig.old_engine, rig.clock, rig.bus);
    EXPECT_TRUE(rig.old_engine->idle_connection());
}

// The committee's S2 (k16): a live reload carries an exchange left open,
// so that a later generation change does not keep a connection whose
// timed-out request may still be answered.
TEST(KeptConnection, ALiveReloadCarriesATimedOutRequest) {
    Rig rig;
    rig.start();
    rig.bus.fault(1, SimBus::Fault::SILENT);
    rig.bus.fault(2, SimBus::Fault::SILENT);
    step_one_exchange(*rig.old_engine, rig.clock, rig.bus);
    ASSERT_FALSE(rig.old_engine->idle_connection());
    const ChannelEngine& engine = rig.reload({.timeout = "300ms"});
    ASSERT_TRUE(rig.taken);
    ASSERT_TRUE(engine.connected());
    EXPECT_FALSE(engine.idle_connection());
}

TEST(KeptConnection, AnAbandonedReadIsNotIdle) {
    Rig rig;
    rig.start();
    rig.transport.abandon();
    step_one_exchange(*rig.old_engine, rig.clock, rig.bus);
    ASSERT_TRUE(rig.old_engine->connected());
    EXPECT_FALSE(rig.old_engine->idle_connection());
}

TEST(KeptConnection, BytesOfALaterFrameHeldAreNotIdle) {
    Rig rig;
    rig.start();
    rig.transport.trailing({std::byte{0x01}, std::byte{0x02}});
    step_one_exchange(*rig.old_engine, rig.clock, rig.bus);
    ASSERT_TRUE(rig.old_engine->connected());
    EXPECT_FALSE(rig.old_engine->idle_connection());
}

TEST(KeptConnection, AConnectionNotMadeIsNotIdle) {
    Rig rig;
    rig.transport.refuse_connects(100, MILLISECOND);
    (void)run_engine(*rig.old_engine, rig.clock, 500 * MILLISECOND);
    EXPECT_FALSE(rig.old_engine->idle_connection());
}

// A new engine on the kept connection: connected at once with the earlier
// counts, no connect made or counted, its devices started as after a
// connect (each reads again), and once only, before its first step.
TEST(KeptConnection, ANewEngineStartsOnItConnectedWithItsCounts) {
    Rig rig;
    rig.start();
    ASSERT_TRUE(rig.old_engine->idle_connection());
    const KeptState kept{.connects = 3, .refused = 2};
    rig.old_engine.reset();
    const std::size_t links_before = rig.tags.links().size();
    const std::int64_t start = rig.clock.monotonic_ns();
    ChannelEngine engine(rig.old_channel(), rig.protocol, rig.transport,
                         rig.clock, rig.tags);
    ASSERT_TRUE(engine.status().ok());
    engine.set_order_host(rig.host);
    ASSERT_TRUE(engine.start_connected(kept));
    EXPECT_FALSE(engine.start_connected(kept));
    EXPECT_TRUE(engine.connected());
    EXPECT_EQ(engine.link(), ChannelLink::CONNECTED);
    EXPECT_EQ(engine.counts().connects, 3U);
    EXPECT_EQ(engine.counts().refused, 2U);
    (void)run_engine(engine, rig.clock, start + 1500 * MILLISECOND);
    EXPECT_EQ(rig.transport.connects(), 1);
    EXPECT_EQ(rig.transport.orderly_closes(), 0);
    EXPECT_EQ(rig.transport.abortive_closes(), 0);
    EXPECT_EQ(engine.counts().connects, 3U);
    EXPECT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
    EXPECT_EQ(engine.failures().state(1), DeviceStatus::RUNNING);
    EXPECT_FALSE(rig.reads_of(1, start).empty());
    EXPECT_FALSE(rig.reads_of(2, start).empty());
    // The link it shows was connected throughout: never connecting.
    const std::vector<ChannelLink>& links = rig.tags.links();
    ASSERT_GT(links.size(), links_before);
    EXPECT_TRUE(std::all_of(
        links.begin() + static_cast<std::ptrdiff_t>(links_before), links.end(),
        [](ChannelLink link) { return link == ChannelLink::CONNECTED; }));
    EXPECT_FALSE(engine.start_connected(kept));
}

// Started once it has stepped: refused, nothing changed.
TEST(KeptConnection, AnEngineThatHasSteppedIsNotStartedConnected) {
    Rig rig;
    (void)rig.old_engine->step();
    EXPECT_FALSE(rig.old_engine->start_connected({.connects = 5}));
    EXPECT_NE(rig.old_engine->counts().connects, 5U);
}

// --- Orders across the swap (the lead's B2) --------------------------------

// One whose output is kept is written once, at its output's new place (d1
// is device 1 after the reload).
TEST(EngineCarry, AQueuedOrderWhoseOutputIsKeptMovesWithIt) {
    Rig rig;
    rig.start();
    rig.queue_order();
    const ChannelEngine& engine = rig.reload({.swap_devices = true});
    ASSERT_TRUE(rig.taken);
    EXPECT_EQ(rig.old_engine->orders(), 0U);
    EXPECT_TRUE(rig.host.ends.empty());
    EXPECT_EQ(engine.orders(), 1U);
    rig.run_new_until(rig.clock.monotonic_ns() + 5 * SECOND);
    EXPECT_EQ(rig.writes_of_125(), 1U);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_OK);
}

// The key case (the committee's B1): the target's gain from 0.1 to 0.01,
// its device kept. The order was checked under the old gain (raw 125 for
// 12.5); written under the new one it would mean 1.25. ABORTED NOT_STARTED,
// never written. (A gain of 1 makes the point an integer, a changed tag
// type, which only a generation change takes.)
TEST(EngineCarryAbort, AGainChangeOfTheTarget) {
    Rig rig;
    rig.start();
    rig.queue_order();
    rig.reload({.d1_divide = "100"});
    ASSERT_TRUE(rig.taken);
    // The other reasons absent: the device kept, the channel kept.
    EXPECT_FALSE(rig.plan.channels[0].reconnect);
    EXPECT_FALSE(rig.plan.channels[0].devices[0].reset);
    EXPECT_EQ(rig.plan.channels[0].devices[0].enable, EnableChange::NONE);
    rig.expect_aborted();
    EXPECT_EQ(rig.new_engine->failures().state(0), DeviceStatus::RUNNING);
}

// The output's own row: one of its keys changed, its target and device
// unchanged.
TEST(EngineCarryAbort, TheOutputsOwnRow) {
    Rig rig;
    rig.start();
    rig.queue_order();
    rig.reload({.d1_sp_extra = ", limits: { min: 0, max: 50 }"});
    ASSERT_TRUE(rig.taken);
    EXPECT_FALSE(rig.plan.channels[0].reconnect);
    EXPECT_FALSE(rig.plan.channels[0].devices[0].reset);
    rig.expect_aborted();
}

// An output removed is no reload at all: the plan refuses it (12, the
// lead's Q2), so no engine takes over and the order stays with the running
// one.
TEST(EngineCarryAbort, AnOutputRemovedRefusesThePlan) {
    Rig rig;
    rig.start();
    rig.queue_order();
    const ReloadPlan plan = rig.plan_of({.d2_sp = false});
    EXPECT_TRUE(plan.refusal.has_value());
    EXPECT_EQ(rig.old_engine->orders(), 1U);
    EXPECT_TRUE(rig.host.ends.empty());
}

// The device's reset row, its output's own keys unchanged.
TEST(EngineCarryAbort, TheDevicesReset) {
    Rig rig;
    rig.start();
    rig.queue_order();
    rig.reload({.d1_p1_register = "7"});
    ASSERT_TRUE(rig.taken);
    EXPECT_FALSE(rig.plan.channels[0].reconnect);
    EXPECT_TRUE(rig.plan.channels[0].devices[0].reset);
    rig.expect_aborted();
}

// The channel's reset row: it reconnects, its devices kept.
TEST(EngineCarryAbort, TheChannelsReconnect) {
    Rig rig;
    rig.start();
    rig.queue_order();
    SimBus other_bus = bus_of();
    SimTransport other(other_bus, rig.clock, LATENCY);
    rig.reload({.max_pending = "8"}, &other);
    ASSERT_TRUE(rig.taken);
    EXPECT_TRUE(rig.plan.channels[0].reconnect);
    EXPECT_FALSE(rig.plan.channels[0].devices[0].reset);
    rig.expect_aborted();
    EXPECT_TRUE(other_bus.log().empty() ||
                std::none_of(other_bus.log().begin(), other_bus.log().end(),
                             [](const LoggedRequest& request) {
                                 return request.write;
                             }));
}

// A READ_NOW follows its point by name: d1's p1, written first now, is
// read, not what stands at its old index.
TEST(EngineCarry, AReadNowFollowsItsPointByName) {
    Rig rig;
    rig.start();
    rig.old_engine->add_order(
        EngineOrder{.ticket = 11,
                    .expiry_ns = rig.clock.monotonic_ns() + 30 * SECOND,
                    .device = 0,
                    .point = point_named(rig.old_channel().devices[0], "p1"),
                    .read_now = true});
    const std::int64_t swap = rig.clock.monotonic_ns();
    rig.reload({.swap_points = true, .d1_p1_group = "slow"});
    ASSERT_TRUE(rig.taken);
    ASSERT_EQ(rig.new_engine->orders(), 1U);
    rig.run_new_until(swap + 100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_OK);
    const std::vector<LoggedRequest> reads = rig.reads_of(1, swap);
    ASSERT_FALSE(reads.empty());
    EXPECT_EQ(reads.front().first, 1U);  // p1's register
}

// A READ_NOW of a reset device is not kept.
TEST(EngineCarry, AReadNowOfAResetDeviceIsAborted) {
    Rig rig;
    rig.start();
    rig.old_engine->add_order(
        EngineOrder{.ticket = 11,
                    .expiry_ns = rig.clock.monotonic_ns() + 30 * SECOND,
                    .device = 0,
                    .point = 0,
                    .read_now = true});
    rig.reload({.d1_p1_register = "7"});
    ASSERT_TRUE(rig.taken);
    EXPECT_EQ(rig.new_engine->orders(), 0U);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_ABORTED);
}

// --- The take-over's refusals (the committee on PR 267) ------------------

// d1's output writes two registers in two steps (a list the compile would
// give a wider target), so that an order stands between its steps.
void two_steps(CompiledConfig& config) {
    for (CompiledDevice& device : config.channels[0].devices) {
        WriteList& list = device.outputs[0].value;
        list.steps[1] = list.steps[0];
        list.steps[1].first += 1;
        list.size = 2;
    }
}

// A write list half sent is never taken over: it would start again at its
// first step, or be answered NOT_STARTED after bytes went out. The caller
// tries again at the next boundary.
std::size_t writes_in(const SimBus& bus) {
    return static_cast<std::size_t>(std::count_if(
        bus.log().begin(), bus.log().end(),
        [](const LoggedRequest& request) { return request.write; }));
}

// Steps the running engine until the first write of the order is sent.
void step_until_written(Rig& rig) {
    for (int step = 0; step < 50 && writes_in(rig.bus) == 0; ++step) {
        (void)rig.old_engine->step();
    }
}

// Steps the running engine until its order in progress is done.
void step_until_done(Rig& rig) {
    for (int step = 0; step < 50 && rig.old_engine->order_in_progress();
         ++step) {
        (void)rig.old_engine->step();
    }
}

TEST(EngineCarry, AnOrderInProgressIsNotTakenOver) {
    Rig rig({}, two_steps);
    rig.start();
    rig.queue_order();
    step_until_written(rig);
    ASSERT_EQ(writes_in(rig.bus), 1U);
    ASSERT_TRUE(rig.old_engine->order_in_progress());
    rig.reload({.timeout = "300ms"});
    EXPECT_FALSE(rig.taken);
    EXPECT_FALSE(rig.old_engine->taken());
    EXPECT_TRUE(rig.host.ends.empty());
    // The running engine finishes it; then the take-over is taken.
    step_until_done(rig);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_OK);
    rig.reload({.timeout = "300ms"});
    EXPECT_TRUE(rig.taken);
}

// A reconnect needs the new endpoint's transport: on the old one it would
// connect to the old address again.
TEST(EngineCarry, AReconnectOnTheOldTransportIsRefused) {
    Rig rig;
    rig.start();
    rig.reload({.max_pending = "8"});
    EXPECT_FALSE(rig.taken);
    EXPECT_FALSE(rig.old_engine->taken());
    EXPECT_EQ(rig.transport.orderly_closes(), 0);
}

// The old engine, once taken over, never steps again, and is not taken
// twice.
TEST(EngineCarry, ATakenEngineNeitherStepsNorIsTakenAgain) {
    Rig rig;
    rig.start();
    rig.reload({.timeout = "300ms"});
    ASSERT_TRUE(rig.taken);
    EXPECT_TRUE(rig.old_engine->taken());
    const std::size_t requests = rig.bus.log().size();
    rig.clock.advance_to(rig.clock.monotonic_ns() + 5 * SECOND);
    (void)rig.old_engine->step();
    EXPECT_EQ(rig.bus.log().size(), requests);
    rig.reload({.timeout = "200ms"});
    EXPECT_FALSE(rig.taken);
}

// --- Cycles and read-backs across a changed plan ---------------------------

// d1's p1 far from p0, so that the normal group reads d1 in two requests.
Change apart() {
    return Change{.d1_p1_register = "100"};
}

// Steps the running engine until d1's normal cycle has read p0 and not yet
// p1; the time of that first read.
std::int64_t in_the_middle_of_a_cycle(Rig& rig) {
    const std::int64_t from = rig.clock.monotonic_ns();
    for (int step = 0; step < 200; ++step) {
        const std::vector<LoggedRequest> reads = rig.reads_of(1, from);
        if (!reads.empty()) {
            EXPECT_EQ(reads.back().first, 0U);
            return reads.back().time_ns;
        }
        rig.clock.advance_to(
            std::max(rig.clock.monotonic_ns(), rig.old_engine->step()));
    }
    ADD_FAILURE() << "no cycle began";
    return 0;
}

// The same plan: the cycle goes on with p1.
TEST(EngineCarryCycle, GoesOnUnderTheSamePlan) {
    Rig rig(apart());
    rig.start();
    ASSERT_EQ(rig.old_channel().devices[0].plan.by_group[1].size(), 2U);
    (void)in_the_middle_of_a_cycle(rig);
    const std::int64_t swap = rig.clock.monotonic_ns();
    Change again = apart();
    again.timeout = "300ms";
    rig.reload(again);
    ASSERT_TRUE(rig.taken);
    rig.run_new_until(swap + 100 * MILLISECOND);
    const std::vector<LoggedRequest> reads = rig.reads_of(1, swap);
    ASSERT_FALSE(reads.empty());
    EXPECT_EQ(reads.front().first, 100U);
}

// Another plan of the same group: the cycle starts again now, from its
// first request, never at a position of the old plan.
TEST(EngineCarryCycle, StartsAgainUnderAChangedPlan) {
    Rig rig(apart());
    rig.start();
    (void)in_the_middle_of_a_cycle(rig);
    const std::int64_t swap = rig.clock.monotonic_ns();
    Change replanned = apart();
    replanned.d1_p1_group = "slow";  // the normal group reads p0 alone
    rig.reload(replanned);
    ASSERT_TRUE(rig.taken);
    ASSERT_FALSE(rig.plan.channels[0].devices[0].reset);
    ASSERT_EQ(rig.new_channel().devices[0].plan.by_group[1].size(), 1U);
    rig.run_new_until(swap + 100 * MILLISECOND);
    const std::vector<LoggedRequest> reads = rig.reads_of(1, swap);
    EXPECT_TRUE(std::any_of(
        reads.begin(), reads.end(),
        [](const LoggedRequest& request) { return request.first == 0; }));
}

// d1's p1 in its own request of the slow group, and d1's output read back
// from it 300 ms after the write: a read of register 1 in the window is
// the read-back.
void read_back_from_p1(CompiledConfig& config) {
    CompiledChannel& channel = config.channels[0];
    CompiledDevice& device = channel.devices[device_named(channel, "d1")];
    CompiledOutput& output = device.outputs[0];
    output.feedback_points = {point_named(device, "p1"), 0};
    output.feedback_count = 1;
    output.settle_ns = 300 * MILLISECOND;
}

std::size_t reads_of_register_1(const Rig& rig, std::int64_t from_ns) {
    const std::vector<LoggedRequest> reads = rig.reads_of(1, from_ns);
    return static_cast<std::size_t>(std::count_if(
        reads.begin(), reads.end(), [](const LoggedRequest& request) {
            return request.first <= 1 && request.first + request.count > 1;
        }));
}

// Writes d1's order and stops before its read-back is handed.
void written_before_read_back(Rig& rig) {
    rig.queue_order();
    for (int step = 0; step < 50 && rig.host.ends.empty(); ++step) {
        (void)rig.old_engine->step();
    }
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_OK);
}

TEST(EngineCarryReadBack, FollowsItsOutputUnderTheSamePlan) {
    const Change slow_p1{.d1_p1_group = "slow"};
    Rig rig(slow_p1, read_back_from_p1);
    rig.start();
    written_before_read_back(rig);
    const std::int64_t swap = rig.clock.monotonic_ns();
    Change again = slow_p1;
    again.timeout = "300ms";
    rig.reload(again);
    ASSERT_TRUE(rig.taken);
    rig.run_new_until(swap + 600 * MILLISECOND);
    EXPECT_EQ(reads_of_register_1(rig, swap), 1U);
}

TEST(EngineCarryReadBack, IsDroppedOnAResetDevice) {
    const Change slow_p1{.d1_p1_group = "slow"};
    Rig rig(slow_p1, read_back_from_p1);
    rig.start();
    written_before_read_back(rig);
    const std::int64_t swap = rig.clock.monotonic_ns();
    Change reset = slow_p1;
    reset.d1_bit_order = "lsb0";  // d1's reset row; p1 stays where it is
    rig.reload(reset);
    ASSERT_TRUE(rig.taken);
    ASSERT_TRUE(rig.plan.channels[0].devices[0].reset);
    // The device starts again and reads its slow group at once; the
    // read-back does not follow.
    rig.run_new_until(swap + 600 * MILLISECOND);
    EXPECT_EQ(reads_of_register_1(rig, swap), 1U);
}

TEST(EngineCarryReadBack, IsDroppedUnderAChangedPlan) {
    const Change slow_p1{.d1_p1_group = "slow"};
    Rig rig(slow_p1, read_back_from_p1);
    rig.start();
    written_before_read_back(rig);
    const std::int64_t swap = rig.clock.monotonic_ns();
    Change replanned = slow_p1;
    replanned.d1_p1_group = "normal";  // a live row that plans d1 again
    rig.reload(replanned);
    ASSERT_TRUE(rig.taken);
    ASSERT_FALSE(rig.plan.channels[0].devices[0].reset);
    // Nothing of d1 is read before the normal group's next cycle: no
    // read-back in the 300 ms after the write, of p1 or of whatever request
    // stands at its old place in the new plan.
    const std::int64_t last = rig.last_read_of(1);
    rig.run_new_until(std::min(swap + 600 * MILLISECOND, last + SECOND - 1));
    EXPECT_TRUE(rig.reads_of(1, swap).empty());
}

// --- Orders still in the worker's ring at a take-over (D-218) -------------

// A DIRECT to d1's output, checked under configuration epoch `epoch`, as
// the command thread puts it in the ring.
detail::Order ring_order(const CompiledChannel& channel, std::uint64_t epoch) {
    detail::Order order{};
    order.ticket = 21;
    order.config_epoch = epoch;
    order.device = device_named(channel, "d1");
    order.output = 0;  // d1_sp
    order.point = 0;   // its target, d1.p0
    order.value.pattern = 125;
    order.value.width = 16;
    order.request.expiry_mono_ns = 30 * SECOND;
    return order;
}

TEST(RingOrders, OneOfTheRunningConfigurationRunsAsIs) {
    Rig rig;
    rig.prepare({.swap_devices = true});
    EngineOrder taken =
        detail::engine_order_of(ring_order(rig.old_channel(), 2));
    const std::uint32_t before = taken.device;
    EXPECT_TRUE(detail::place_ring_order(2, 2, rig.carry, taken));
    EXPECT_EQ(taken.device, before);
    // An order made before epochs were stamped (0) is the running one's too.
    EXPECT_TRUE(detail::place_ring_order(0, 2, rig.carry, taken));
    EXPECT_EQ(taken.device, before);
}

TEST(RingOrders, OneOfTheConfigurationBeforeFollowsItsOutputsName) {
    Rig rig;
    rig.prepare({.swap_devices = true});
    EngineOrder taken =
        detail::engine_order_of(ring_order(rig.old_channel(), 1));
    ASSERT_EQ(taken.device, device_named(rig.old_channel(), "d1"));
    EXPECT_TRUE(detail::place_ring_order(1, 2, rig.carry, taken));
    // d1 is the second device of the new configuration.
    EXPECT_EQ(taken.device, device_named(rig.new_channel(), "d1"));
    EXPECT_NE(taken.device, device_named(rig.old_channel(), "d1"));
    EXPECT_EQ(taken.pattern, 125U);
}

TEST(RingOrders, OneWhoseOutputEndsIsAbortedOnceWithNothingSent) {
    Rig rig;
    rig.prepare({.d1_divide = "100"});  // d1_sp's own row: it ends
    detail::OrderLink link(4, 1);
    ASSERT_TRUE(link.open(-1).ok());
    detail::Order queued = ring_order(rig.old_channel(), 1);
    ASSERT_TRUE(link.admit(queued));
    detail::Order order{};
    ASSERT_TRUE(link.take_order(order));
    EngineOrder taken = detail::engine_order_of(order);
    EXPECT_FALSE(
        detail::place_ring_order(order.config_epoch, 2, rig.carry, taken));
    // What the worker does then: refused with that status, once.
    EXPECT_TRUE(link.refuse(order, SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    EXPECT_FALSE(link.refuse(order, SCADA_RESULT_ABORTED, Reason::NOT_STARTED));
    detail::Outcome outcome{};
    ASSERT_TRUE(link.take_outcome(outcome));
    EXPECT_EQ(outcome.ticket, 21U);
    EXPECT_FALSE(outcome.sent);
    EXPECT_EQ(outcome.status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(outcome.reason, static_cast<std::uint16_t>(Reason::NOT_STARTED));
    EXPECT_FALSE(link.take_outcome(outcome));
    // Nothing of it reached the device.
    EXPECT_TRUE(std::none_of(
        rig.bus.log().begin(), rig.bus.log().end(),
        [](const LoggedRequest& request) { return request.write; }));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::test
