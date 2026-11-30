// What follows a write (driver interface contract 8.10; decision D-183):
// the tag of a write-only target shows the value written on OK, UNCERTAIN
// and LOCAL_TIME, and is never GOOD (the committee on 6b-3, Q5).

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "sim_transport.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <vector>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the test data
// NOLINTBEGIN(misc-non-private-member-variables-in-classes): test rigs whose parts are their interface

constexpr std::int64_t LATENCY = MILLISECOND;
constexpr std::uint32_t TARGET = 50;  // the output's register

// The worker's side: the epochs it gives and every end it gets.
struct Host final : OrderHost {
    std::map<std::uint32_t, std::uint64_t> epochs;
    std::vector<OrderEnd> ends;

    SCADA_RT [[nodiscard]] std::uint64_t epoch(
        std::uint32_t device) const noexcept override {
        const auto found = epochs.find(device);
        return found == epochs.end() ? 0 : found->second;
    }
    SCADA_RT bool claim(std::uint64_t /*ticket*/) noexcept override {
        return true;
    }
    SCADA_RT void ended(const OrderEnd& end) noexcept override {
        ends.push_back(end);
    }
};

// One device on unit 1: point 0 polled, point 1 the output's target at
// register TARGET, write-only when `wo`.
CompiledChannel channel_of(bool write_only) {
    std::vector<PointSpec> points = adjacent(0, 1, 1);
    points.push_back(PointSpec{.first = TARGET,
                               .group = 1,
                               .access = write_only ? Access::WO : Access::RW});
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = points}}, ReadRules{});
    channel.connection.reconnect_min_ns = SECOND;
    channel.connection.reconnect_max_ns = 8 * SECOND;
    CompiledDevice& device = channel.devices[0];
    device.failure = FailureRules{.timeout_ns = 100 * MILLISECOND,
                                  .write_timeout_ns = 100 * MILLISECOND,
                                  .retries = 0,
                                  .demote_after = 3,
                                  .backoff_ns = SECOND,
                                  .backoff_max_ns = 4 * SECOND};
    WriteList list;
    list.size = 1;
    list.steps[0] = WriteStep{.unit_id = 1, .first = TARGET, .count = 1};
    device.outputs.push_back(CompiledOutput{.name = "d1.out",
                                            .point = 1,
                                            .kind = OutputKind::SETPOINT,
                                            .value = list});
    return channel;
}

struct Rig {
    explicit Rig(bool write_only) : channel(channel_of(write_only)) {
        bus.map(1, 0, 0, 199);
        engine.set_order_host(host);
    }
    void run_for(std::int64_t duration_ns) {
        (void)run_engine(engine, clock, clock.monotonic_ns() + duration_ns);
    }
    void start() {
        run_for(SECOND / 2);
        ASSERT_EQ(engine.failures().state(0), DeviceStatus::RUNNING);
        host.epochs[0] = engine.failures().epoch(0);
    }
    // A write of `pattern`, whose device holds `shown` after it.
    [[nodiscard]] EngineOrder order(std::uint64_t ticket, std::uint64_t pattern,
                                    std::int64_t shown) const {
        return EngineOrder{.ticket = ticket,
                           .expiry_ns = clock.monotonic_ns() + 10 * SECOND,
                           .epoch = host.epoch(0),
                           .pattern = pattern,
                           .width = 16,
                           .written = int64_value(shown)};
    }
    [[nodiscard]] RecordingTags::Written target() const {
        return tags.point(0, 1);
    }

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

TEST(EngineWrittenTag, AWoTargetShowsTheValueWrittenUncertainWithLocalTime) {
    Rig rig(true);
    rig.start();
    ASSERT_EQ(rig.target().writes, 0);  // a wo point is never polled
    rig.engine.add_order(rig.order(1, 551, 551));
    const std::int64_t sent_wall = rig.clock.realtime_ns();
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    const RecordingTags::Written shown = rig.target();
    EXPECT_EQ(shown.writes, 1);
    EXPECT_EQ(shown.value, 551);
    EXPECT_EQ(shown.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(rig.tags.has_flag(0, 1, tag::QualityFlag::LOCAL_TIME));
    // The time of the OK: after the send, at the answer.
    EXPECT_GT(shown.time_ns, sent_wall);
    EXPECT_LE(shown.time_ns, rig.clock.realtime_ns());
}

TEST(EngineWrittenTag, TheTagShowsWhatTheDeviceHoldsNotTheRawPattern) {
    // Q5: WriteValue::written, carried by the order (55.06 shows as 55.1).
    Rig rig(true);
    rig.start();
    rig.engine.add_order(rig.order(1, 0x0227, 551));
    rig.run_for(50 * MILLISECOND);
    EXPECT_EQ(rig.target().value, 551);
}

TEST(EngineWrittenTag, AWriteNotOkLeavesTheTagAlone) {
    // On OK only: a refused write and a write not answered show nothing.
    Rig rig(true);
    rig.start();
    rig.bus.script_writes(1, {{SimBus::WriteAnswer::REFUSED, 3},
                              {SimBus::WriteAnswer::SILENT, 0}});
    rig.engine.add_order(rig.order(1, 7, 7));
    rig.run_for(50 * MILLISECOND);
    rig.engine.add_order(rig.order(2, 8, 8));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.host.ends[0].answer.status, SCADA_RESULT_DEVICE_ERROR);
    EXPECT_EQ(rig.host.ends[1].answer.status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(rig.target().writes, 0);
}

TEST(EngineWrittenTag, AWritableTargetIsShownByItsPollsOnly) {
    // An rw target is read: its poll, not the write, sets its tag.
    Rig rig(false);
    rig.start();
    const int polled = rig.target().writes;
    rig.engine.add_order(rig.order(1, 9, 9));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.target().writes, polled);
    EXPECT_NE(rig.target().quality, tag::Quality::UNCERTAIN);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
