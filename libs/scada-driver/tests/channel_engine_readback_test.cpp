// What follows a write (driver interface contract 8.10; decision D-183):
// the tag of a write-only target shows the value written on OK, UNCERTAIN
// and LOCAL_TIME, and is never GOOD (the committee on 6b-3, Q5).

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "loopback.h"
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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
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
    std::vector<std::int64_t> ended_at;  // the clock at each end
    const SimClock* clock = nullptr;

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
        ended_at.push_back(clock == nullptr ? 0 : clock->monotonic_ns());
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

constexpr std::uint32_t SLOW_GROUP = 2;  // 10 s: no poll in a test's window

// Unit 1: point 0 at register 0 of space 0 in the slow group, the output's
// feedback; point 1 the wo target; point 2 at register 0 of space 1, a
// second feedback read by a request of its own. The output's feedback is
// `feedback` points of {0, 2}, read back `settle_ns` after the write.
CompiledChannel read_back_channel(std::int64_t settle_ns,
                                  std::uint8_t feedback = 1) {
    const std::vector<PointSpec> points{
        PointSpec{.first = 0, .group = SLOW_GROUP},
        PointSpec{.first = TARGET, .group = SLOW_GROUP, .access = Access::WO},
        PointSpec{.first = 0, .group = SLOW_GROUP, .space = 1}};
    CompiledChannel channel = make_channel(
        {{.name = "d1", .unit_id = 1, .points = points}}, ReadRules{});
    CompiledChannel shaped = channel_of(true);
    channel.connection = shaped.connection;
    CompiledDevice& device = channel.devices[0];
    device.failure = shaped.devices[0].failure;
    device.outputs = shaped.devices[0].outputs;
    CompiledOutput& output = device.outputs[0];
    output.feedback_points = {0, 2};
    output.feedback_count = feedback;
    output.settle_ns = settle_ns;
    return channel;
}

struct Rig {
    explicit Rig(bool write_only) : Rig(channel_of(write_only)) {}
    explicit Rig(CompiledChannel made) : channel(std::move(made)) {
        bus.map(1, 0, 0, 199);
        bus.map(1, 1, 0, 199);
        host.clock = &clock;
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
    // The reads of register 0 of `space` in the bus's log, from `from`.
    [[nodiscard]] std::vector<LoggedRequest> reads(
        std::size_t from, std::uint8_t space = 0) const {
        std::vector<LoggedRequest> out;
        const std::vector<LoggedRequest>& log = bus.log();
        for (std::size_t index = from; index < log.size(); ++index) {
            if (!log[index].write && log[index].space == space &&
                log[index].first == 0) {
                out.push_back(log[index]);
            }
        }
        return out;
    }
    // The time of the first write in the bus's log from `from`.
    [[nodiscard]] std::int64_t write_time(std::size_t from) const {
        const std::vector<LoggedRequest>& log = bus.log();
        for (std::size_t index = from; index < log.size(); ++index) {
            if (log[index].write) {
                return log[index].time_ns;
            }
        }
        return -1;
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

TEST(EngineReadBack, TheFeedbackIsReadOnceSettleAfterTheWritesAnswer) {
    // 8.10, Q3: from the write's end; one read, its sample processed.
    Rig rig(read_back_channel(200 * MILLISECOND));
    rig.start();
    rig.bus.set(1, 0, 0, 77);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(150 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    EXPECT_TRUE(rig.reads(from).empty());  // not before `settle`
    rig.run_for(SECOND);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);
    // `settle` after the write's answer (Q3), at once then.
    const std::int64_t answered = rig.host.ended_at.back();
    EXPECT_GE(answered, rig.write_time(from) + LATENCY);
    EXPECT_GE(reads[0].time_ns, answered + 200 * MILLISECOND);
    EXPECT_LT(reads[0].time_ns, answered + 210 * MILLISECOND);
    EXPECT_EQ(rig.tags.point(0, 0).value, 77);
    EXPECT_EQ(rig.tags.point(0, 0).time_ns,
              reads[0].time_ns + LATENCY + SimClock::REALTIME_OFFSET_NS);
}

TEST(EngineReadBack, ARefusedWriteIsNotReadBack) {
    // After OK, PARTIAL or TIMEOUT only (8.10).
    Rig rig(read_back_channel(0));
    rig.start();
    rig.bus.script_writes(
        1, {{SimBus::WriteAnswer::REFUSED, 3}, {SimBus::WriteAnswer::BUSY, 0}});
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    rig.engine.add_order(rig.order(2, 5, 5));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_TRUE(rig.reads(from).empty());
}

TEST(EngineReadBack, ATimeOutThatClosedTheConnectionLeavesItToThePolls) {
    // Q-d: a lost connection drops the read-back; the feedback is next read
    // by its group's poll after the reconnect, at the group's period.
    Rig rig(read_back_channel(0));
    rig.start();
    rig.bus.script_writes(1, {{SimBus::WriteAnswer::SILENT, 0}});
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(300 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_EQ(rig.host.ends.back().answer.status, SCADA_RESULT_TIMEOUT);
    EXPECT_TRUE(rig.reads(from).empty());  // no read-back on the closed link
    rig.run_for(3 * SECOND);
    EXPECT_TRUE(rig.reads(from).empty());  // reconnected, not polled yet
    rig.run_for(8 * SECOND);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);  // the slow group's next poll, at 10 s
    EXPECT_EQ(reads[0].time_ns, 10 * SECOND);
}

TEST(EngineReadBack, ANewerWriteOfTheOutputReplacesItsReadBack) {
    Rig rig(read_back_channel(300 * MILLISECOND));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    rig.engine.add_order(rig.order(2, 6, 6));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);
    EXPECT_GE(reads[0].time_ns,
              rig.bus.log().at(from + 1).time_ns + 300 * MILLISECOND);
}

TEST(EngineReadBack, AReadBackWaitsForTheOrdersAndNeverEntersOne) {
    // Q-a: never into an order's pacing gap. Two writes 200 ms apart by
    // the write interval: the read-back of the first, due at once, comes
    // after the second.
    CompiledChannel channel = read_back_channel(0);
    channel.devices[0].pacing.min_write_interval_ns = 200 * MILLISECOND;
    Rig rig(std::move(channel));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.engine.add_order(rig.order(2, 6, 6));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    const std::vector<LoggedRequest>& log = rig.bus.log();
    ASSERT_EQ(log.size(), from + 3);
    EXPECT_TRUE(log[from].write);
    EXPECT_TRUE(log[from + 1].write);
    EXPECT_FALSE(log[from + 2].write);
}

TEST(EngineReadBack, AReadBackIsAReadNotDelayedByTheWriteInterval) {
    // Q-a: a read obeys the request pacing only.
    CompiledChannel channel = read_back_channel(0);
    channel.devices[0].pacing.min_write_interval_ns = SECOND;
    Rig rig(std::move(channel));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);
    EXPECT_LT(reads[0].time_ns, rig.write_time(from) + 20 * MILLISECOND);
}

TEST(EngineReadBack, TwoFeedbackPointsOfTwoRequestsAreReadOnceEach) {
    // Q-c: two entries, due together, each sent once.
    Rig rig(read_back_channel(50 * MILLISECOND, 2));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(SECOND);
    EXPECT_EQ(rig.reads(from, 0).size(), 1U);
    EXPECT_EQ(rig.reads(from, 1).size(), 1U);
}

TEST(EngineReadBack, TheStopRunsNoReadBack) {
    // B3: dropped at the stop.
    Rig rig(read_back_channel(300 * MILLISECOND));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    rig.engine.finish_started();
    rig.run_for(SECOND);
    EXPECT_TRUE(rig.reads(from).empty());
}

TEST(EngineReadBack, AFeedbackOnlyInASideEffectRequestIsNotReadBack) {
    // B1: a read-back sends only a request that changes nothing.
    // Only point 0's request: the device's other request makes it RUNNING,
    // and is its probe and keep-alive, which never read a side effect.
    CompiledChannel channel = read_back_channel(0);
    ReadPlan& plan = channel.devices[0].plan;
    for (std::uint32_t index = 0; index < plan.requests.size(); ++index) {
        Request& request = plan.requests[index];
        request.side_effect =
            std::find(request.points.begin(), request.points.end(), 0U) !=
            request.points.end();
        if (!request.side_effect) {
            plan.probe = index;
            if (plan.keepalive.has_value()) {
                plan.keepalive = index;
            }
        }
    }
    Rig rig(std::move(channel));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    EXPECT_TRUE(rig.reads(from).empty());
}

TEST(EngineReadBack, ADeviceDemotedBeforeItsReadBackIsNotReadBack) {
    // The gate: RUNNING with the epoch it was armed in; a read-back never
    // probes. The device is demoted by three READ_NOWs of point 2 that time
    // out (they count toward demotion), and its probe reads point 2 too, so
    // a read of point 0 could only be the read-back.
    CompiledChannel channel = read_back_channel(SECOND);
    ReadPlan& plan = channel.devices[0].plan;
    for (std::uint32_t index = 0; index < plan.requests.size(); ++index) {
        const std::vector<std::uint32_t>& points = plan.requests[index].points;
        if (std::find(points.begin(), points.end(), 2U) != points.end()) {
            plan.probe = index;
        }
    }
    Rig rig(std::move(channel));
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    rig.bus.fault(1, SimBus::Fault::SILENT);
    for (std::uint64_t ticket = 2; ticket <= 4; ++ticket) {
        rig.engine.add_order(
            EngineOrder{.ticket = ticket,
                        .expiry_ns = rig.clock.monotonic_ns() + 10 * SECOND,
                        .epoch = rig.host.epoch(0),
                        .point = 2,
                        .read_now = true});
        rig.run_for(150 * MILLISECOND);
    }
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::DEMOTED);
    const std::size_t from = rig.bus.log().size();
    rig.run_for(2 * SECOND);  // past the read-back's due time
    EXPECT_TRUE(rig.reads(from, 0).empty());
}

TEST(EngineReadBack, AReadBackReadsAfterTheWritesLastSend) {
    // The committee on 6b-3, freshness: the command thread counts a target
    // updated strictly after the write's last send as its readback (D-181).
    // A read-back is sent after the write's answer, so its sample is.
    Rig rig(read_back_channel(0));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);
    EXPECT_GT(reads[0].time_ns, rig.host.ends[0].last_sent_ns);
}

TEST(EngineReadBack, AReadNowQueuedBeforeAWriteReadsBeforeIt) {
    // Freshness: a READ_NOW queued before a write runs first, so its sample
    // is older than the write's last send and is not its readback.
    Rig rig(read_back_channel(SECOND));
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(
        EngineOrder{.ticket = 1,
                    .expiry_ns = rig.clock.monotonic_ns() + 10 * SECOND,
                    .epoch = rig.host.epoch(0),
                    .point = 0,
                    .read_now = true});
    rig.engine.add_order(rig.order(2, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);  // the READ_NOW; the read-back is later
    EXPECT_LT(reads[0].time_ns, rig.host.ends[1].last_sent_ns);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
