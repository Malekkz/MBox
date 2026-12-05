// What follows a write (driver interface contract 8.10; decision D-183):
// the tag of a write-only target shows the value written on OK, UNCERTAIN
// and LOCAL_TIME, and is never GOOD (the committee on 6b-3, Q5).

#include "scada/driver/channel_engine.h"

#include "channel_builder.h"
#include "loopback.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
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
#include <span>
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
    SCADA_RT bool auto_allowed(std::uint32_t /*device*/,
                               std::uint32_t /*output*/) noexcept override {
        return true;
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

// As read_back_channel, with point 2 in the fast group (200 ms): a device
// that went INITIALISING is RUNNING again at its next poll's answer, long
// before the read-back is due.
CompiledChannel fast_point_channel(std::int64_t settle_ns) {
    CompiledChannel shaped = read_back_channel(settle_ns);
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {PointSpec{.first = 0, .group = SLOW_GROUP},
                     PointSpec{.first = TARGET,
                               .group = SLOW_GROUP,
                               .access = Access::WO},
                     PointSpec{.first = 0, .group = 0, .space = 1}}}},
        ReadRules{});
    channel.connection = shaped.connection;
    channel.devices[0].failure = shaped.devices[0].failure;
    channel.devices[0].outputs = shaped.devices[0].outputs;
    return channel;
}

// Unit 1, paced 50 ms between requests: point 0 (register 0) and its
// companion point 1 (register 100) in two chained requests of the fast
// group; point 2 the wo target; point 3 (register 0 of space 1, slow
// group) the output's feedback, read back `settle_ns` after the write.
CompiledChannel chained_channel(std::int64_t settle_ns) {
    CompiledChannel shaped = read_back_channel(settle_ns);
    CompiledChannel channel = make_channel(
        {{.name = "d1",
          .unit_id = 1,
          .points = {PointSpec{.first = 0, .companions = {1}},
                     PointSpec{.first = 100},
                     PointSpec{.first = TARGET,
                               .group = SLOW_GROUP,
                               .access = Access::WO},
                     PointSpec{.first = 0, .group = SLOW_GROUP, .space = 1}},
          .pacing = Pacing{.min_request_interval_ns = 50 * MILLISECOND}}},
        ReadRules{.max_units = 4});
    channel.connection = shaped.connection;
    channel.devices[0].failure = shaped.devices[0].failure;
    channel.devices[0].outputs = shaped.devices[0].outputs;
    CompiledOutput& output = channel.devices[0].outputs[0];
    output.point = 2;
    output.feedback_points = {3, 3};
    return channel;
}

// Two units: d1 (unit 1) with point 0 in the slow group and the wo
// target, its output 0 a single write whose feedback is d2's point 0, and
// its output 1 a list of two writes, 200 ms apart by the write interval;
// d2 (unit 2) with point 0 at register 0 of space 0 in the slow group.
CompiledChannel two_unit_channel() {
    CompiledChannel shaped = read_back_channel(0);
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {PointSpec{.first = 0, .group = SLOW_GROUP},
                                  PointSpec{.first = TARGET,
                                            .group = SLOW_GROUP,
                                            .access = Access::WO}}},
                      {.name = "d2",
                       .unit_id = 2,
                       .points = {PointSpec{.first = 0, .group = SLOW_GROUP}}}},
                     ReadRules{});
    channel.connection = shaped.connection;
    CompiledDevice& device = channel.devices[0];
    device.failure = shaped.devices[0].failure;
    channel.devices[1].failure = shaped.devices[0].failure;
    device.pacing.min_write_interval_ns = 200 * MILLISECOND;
    device.outputs = shaped.devices[0].outputs;
    CompiledOutput& output = device.outputs[0];
    output.feedback_device = 1;
    output.feedback_points = {0, 0};
    output.feedback_count = 1;
    output.settle_ns = 0;
    CompiledOutput list = shaped.devices[0].outputs[0];
    list.name = "d1.list";
    list.feedback_count = 0;
    WriteList steps;
    steps.size = 2;
    steps.steps[0] = WriteStep{.unit_id = 1, .first = TARGET, .count = 1};
    steps.steps[1] = WriteStep{.unit_id = 1, .first = TARGET + 1, .count = 1};
    list.value = steps;
    device.outputs.push_back(list);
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
    // The reads of unit `unit_id` in the bus's log, from `from`.
    [[nodiscard]] std::size_t reads_of_unit(std::size_t from,
                                            std::uint8_t unit_id) const {
        const std::vector<LoggedRequest>& log = bus.log();
        return static_cast<std::size_t>(
            std::count_if(log.begin() + static_cast<std::ptrdiff_t>(from),
                          log.end(), [unit_id](const LoggedRequest& logged) {
                              return !logged.write && logged.unit_id == unit_id;
                          }));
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

TEST(EngineReadBack, AFeedbackOnADisabledDeviceIsNotReadBackAndNeverSpins) {
    // The review of PR 225, blocking: the scheduler refuses an order for a
    // disabled device, and the refused read-back stayed armed, so every
    // step came back to it at once (100 of 100 steps returned at once).
    // Neither is armed nor kept now. d2 (unit 2) is disabled and holds the
    // output's feedback.
    CompiledChannel shaped = read_back_channel(0);
    CompiledChannel channel =
        make_channel({{.name = "d1",
                       .unit_id = 1,
                       .points = {PointSpec{.first = 0, .group = SLOW_GROUP},
                                  PointSpec{.first = TARGET,
                                            .group = SLOW_GROUP,
                                            .access = Access::WO}}},
                      {.name = "d2",
                       .unit_id = 2,
                       .points = {PointSpec{.first = 0, .group = SLOW_GROUP}},
                       .enabled = false}},
                     ReadRules{});
    channel.connection = shaped.connection;
    channel.devices[0].failure = shaped.devices[0].failure;
    channel.devices[0].outputs = shaped.devices[0].outputs;
    CompiledOutput& output = channel.devices[0].outputs[0];
    output.feedback_device = 1;
    output.feedback_points = {0, 0};
    output.feedback_count = 1;
    Rig rig(std::move(channel));
    rig.bus.map(2, 0, 0, 199);
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    // Nothing is due in the next second: the slow group polls at 10 s.
    const std::size_t from = rig.bus.log().size();
    const std::size_t steps =
        run_engine(rig.engine, rig.clock, rig.clock.monotonic_ns() + SECOND);
    EXPECT_LT(steps, 10U);
    EXPECT_EQ(rig.bus.log().size(), from);
}

TEST(EngineReadBack, ATimeOutOnASerialLineIsReadBackAfterItsDeadline) {
    // 8.10: after TIMEOUT too. A serial line keeps the link (7.2), so the
    // read-back is sent `settle` after the write's deadline (Q3).
    CompiledChannel channel = read_back_channel(50 * MILLISECOND);
    channel.transport = TransportKind::SERIAL;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.script_writes(1, {{SimBus::WriteAnswer::SILENT, 0}});
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer.status, SCADA_RESULT_TIMEOUT);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 1U);
    EXPECT_GE(reads[0].time_ns,
              rig.write_time(from) + (150 * MILLISECOND));  // 100 + 50 ms
}

TEST(EngineReadBack, APartialListIsReadBack) {
    // 8.10: after PARTIAL too: the first write of the list was executed.
    CompiledChannel channel = read_back_channel(0);
    WriteList list;
    list.size = 2;
    list.steps[0] = WriteStep{.unit_id = 1, .first = TARGET, .count = 1};
    list.steps[1] = WriteStep{.unit_id = 1, .first = TARGET + 1, .count = 1};
    channel.devices[0].outputs[0].value = list;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.script_writes(
        1, {{SimBus::WriteAnswer::OK, 0}, {SimBus::WriteAnswer::REFUSED, 9}});
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer.status, SCADA_RESULT_DEVICE_ERROR);
    ASSERT_EQ(rig.host.ends.back().answer.reason, Reason::PARTIAL);
    EXPECT_EQ(rig.reads(from).size(), 1U);
}

TEST(EngineReadBack, ARestartBeforeTheReadBackDropsIt) {
    // The gate at the run: the epoch it was armed in. Point 2, polled
    // every 200 ms, `decreases`: a restart moves the epoch, and the next
    // poll makes the device RUNNING again before the read-back is due. The
    // connection stayed, so only the gate stops it.
    CompiledChannel channel = fast_point_channel(2 * SECOND);
    channel.devices[0].restart_indication = {
        RestartRule{.point = 2, .kind = RestartRule::Kind::DECREASES}};
    Rig rig(std::move(channel));
    rig.bus.set(1, 1, 0, 5);
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    const std::uint64_t armed = rig.engine.failures().epoch(0);
    rig.bus.set(1, 1, 0, 3);
    rig.run_for(SECOND);
    ASSERT_EQ(rig.engine.restarts(0), 1U);
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::RUNNING);
    ASSERT_NE(rig.engine.failures().epoch(0), armed);
    const std::size_t from = rig.bus.log().size();
    rig.run_for(2 * SECOND);  // past the read-back's due time
    EXPECT_TRUE(rig.reads(from, 0).empty());
}

TEST(EngineReadBack, AReadBackIsNeverAProbe) {
    // A read-back that times out on a RUNNING device is a failed request
    // of the device, counted toward its demotion (7.4), not a probe.
    Rig rig(read_back_channel(50 * MILLISECOND));
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(10 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.engine.failures().failures(0), 0U);
    rig.bus.fault(1, SimBus::Fault::SILENT);
    const std::size_t from = rig.bus.log().size();
    rig.run_for(300 * MILLISECOND);
    ASSERT_EQ(rig.reads(from).size(), 1U);
    EXPECT_EQ(rig.engine.failures().failures(0), 1U);
    EXPECT_EQ(rig.engine.failures().state(0), DeviceStatus::RUNNING);
}

TEST(EngineReadBack, ARefusalAsAWholeIsReadByTheSplitFormOnce) {
    // As a READ_NOW (6.3): points 0 and 1 in one request, register 1 taken
    // off the device after the start; the read-back of point 0 is refused
    // as a whole, and its split form, sent once, reads it. The unit answers
    // after 1.5 s, within its 3 s time-out: neither read is a probe, whose
    // wait is at most 1 s (7.4).
    CompiledChannel shaped = read_back_channel(50 * MILLISECOND);
    std::vector<PointSpec> points = adjacent(0, 2, SLOW_GROUP);
    points.push_back(
        PointSpec{.first = TARGET, .group = SLOW_GROUP, .access = Access::WO});
    CompiledChannel channel =
        make_channel({{.name = "d1", .unit_id = 1, .points = points}},
                     ReadRules{.max_units = 64});
    channel.connection = shaped.connection;
    channel.devices[0].failure = shaped.devices[0].failure;
    channel.devices[0].outputs = shaped.devices[0].outputs;
    CompiledOutput& output = channel.devices[0].outputs[0];
    output.point = 2;
    output.feedback_points = {0, 0};
    channel.devices[0].failure.timeout_ns = 3 * SECOND;
    Rig rig(std::move(channel));
    rig.start();
    rig.bus.unmap(1, 0, 1);
    rig.bus.set(1, 0, 0, 44);
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(10 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    rig.transport.latency(1, 1500 * MILLISECOND);
    rig.run_for(5 * SECOND);
    const std::vector<LoggedRequest> reads = rig.reads(from);
    ASSERT_EQ(reads.size(), 2U);  // the whole, then the form
    EXPECT_EQ(reads[0].count, 2U);
    EXPECT_EQ(reads[1].count, 1U);
    EXPECT_EQ(rig.tags.point(0, 0).value, 44);
    EXPECT_EQ(rig.tags.point(0, 0).quality, tag::Quality::GOOD);
}

TEST(EngineReadBack, APeerCloseSeenByTheReadBackSendsNothing) {
    // 7.3: checked before the read-back's send, which then loses the
    // connection and sends nothing.
    Rig rig(read_back_channel(300 * MILLISECOND));
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    const std::uint64_t requests = rig.engine.counts().requests;
    const std::uint64_t losses = rig.engine.counts().losses;
    rig.transport.close_by_peer_after_checks(1);
    rig.run_for(300 * MILLISECOND);
    EXPECT_EQ(rig.engine.counts().requests, requests);
    EXPECT_EQ(rig.engine.counts().losses, losses + 1);
    EXPECT_EQ(rig.engine.failures().failures(0), 0U);
}

TEST(EngineReadBack, ALostConnectionDropsIt) {
    // Q-d: dropped at the loss. The device is RUNNING again, by its fast
    // poll, before the read-back is due; its epoch moved (CONNECTING), so
    // the gate at the run stops it too.
    Rig rig(fast_point_channel(2500 * MILLISECOND));
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    const int connects = rig.transport.connects();
    rig.transport.close_by_peer();
    const std::size_t from = rig.bus.log().size();
    rig.run_for(1500 * MILLISECOND);
    ASSERT_GT(rig.transport.connects(), connects);
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::RUNNING);
    rig.run_for(2 * SECOND);  // past the read-back's due time
    EXPECT_TRUE(rig.reads(from, 0).empty());
}

TEST(EngineReadBack, AnOwnCloseDropsItEvenWhenTheReconnectKeepsTheEpoch) {
    // Q-d: a READ_NOW sent in part closes the connection (7.3). The
    // reconnect comes within `connect_timeout`, so states and the epoch are
    // kept (R-17) and the gate at the run would not stop it: the drop at
    // the close does.
    Rig rig(read_back_channel(2500 * MILLISECOND));
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(50 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    const std::uint64_t armed = rig.engine.failures().epoch(0);
    const int connects = rig.transport.connects();
    rig.transport.partial_sends(1);
    rig.engine.add_order(
        EngineOrder{.ticket = 2,
                    .expiry_ns = rig.clock.monotonic_ns() + SECOND,
                    .epoch = rig.host.epoch(0),
                    .point = 2,
                    .read_now = true});
    const std::size_t from = rig.bus.log().size();
    rig.run_for(1500 * MILLISECOND);
    ASSERT_GT(rig.transport.connects(), connects);
    ASSERT_EQ(rig.engine.failures().state(0), DeviceStatus::RUNNING);
    ASSERT_EQ(rig.engine.failures().epoch(0), armed);
    rig.run_for(2 * SECOND);  // past the read-back's due time
    EXPECT_TRUE(rig.reads(from, 0).empty());
}

TEST(EngineReadBack, OneReadBackAtATimeLeavesTheSchedulerAPlaceForAWrite) {
    // The scheduler holds max_pending_writes + 1 orders: the one more is
    // the read-back's. With two read-backs due together and the request
    // pacing holding the first, a write the queue admits is not BUSY.
    CompiledChannel channel = read_back_channel(0, 2);
    channel.max_pending_writes = 1;
    channel.devices[0].pacing.min_request_interval_ns = 500 * MILLISECOND;
    Rig rig(std::move(channel));
    rig.start();
    rig.run_for(SECOND);  // past the pacing of the start's polls
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);  // the read-backs wait for the pacing
    ASSERT_EQ(rig.host.ends.size(), 1U);
    for (int wake = 0; wake < 3; ++wake) {
        (void)rig.engine.step();  // the worker woken, as by a new order
    }
    rig.engine.add_order(rig.order(2, 6, 6));
    rig.run_for(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    EXPECT_EQ(rig.host.ends.back().answer, Answer{});
}

TEST(EngineReadBack, NoReadBackOfAnotherUnitRunsBetweenTheWritesOfAList) {
    // Q-a: never into a list, even where the scheduler could send it: the
    // feedback is on unit 2, the list on unit 1 waits 200 ms between its
    // writes.
    Rig rig(two_unit_channel());
    rig.bus.map(2, 0, 0, 199);
    rig.start();
    ASSERT_EQ(rig.engine.failures().state(1), DeviceStatus::RUNNING);
    const std::size_t from = rig.bus.log().size();
    const EngineOrder single = rig.order(1, 5, 5);
    EngineOrder list = rig.order(2, 6, 6);
    list.output = 1;
    rig.engine.add_order(single);
    rig.engine.add_order(list);
    rig.run_for(SECOND);
    ASSERT_EQ(rig.host.ends.size(), 2U);
    const std::vector<LoggedRequest>& log = rig.bus.log();
    ASSERT_EQ(log.size(), from + 4);
    EXPECT_TRUE(log[from].write);
    EXPECT_TRUE(log[from + 1].write);
    EXPECT_TRUE(log[from + 2].write);
    EXPECT_FALSE(log[from + 3].write);
    EXPECT_EQ(log[from + 3].unit_id, 2U);
}

TEST(EngineReadBack, AReadBackBetweenTheRequestsOfAChainDropsWhatItHeld) {
    // The review of PR 225, item 2: one rule for every order step. The
    // read-back of point 3, due at 1.421 s, goes between the chain's two
    // requests (1.4 s and 1.45 s) and drops the chain (D2, D-180); the
    // worker drops what it held of it too. Register 0 then no longer
    // answers: the chain read again fails at its first request, and the
    // value read before the read-back is never published after it.
    Rig rig(chained_channel(920 * MILLISECOND));
    rig.bus.set(1, 0, 0, 1);
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(10 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    ASSERT_EQ(rig.host.ended_at[0], 501 * MILLISECOND + 1);
    (void)run_engine(rig.engine, rig.clock, 1410 * MILLISECOND);
    ASSERT_EQ(rig.bus.log().back().first, 0U);  // the chain's first, at 1.4 s
    ASSERT_EQ(rig.bus.log().back().time_ns, 1400 * MILLISECOND);
    rig.bus.set(1, 0, 0, 2);
    rig.bus.silent_from(1, 0, 0);
    const std::size_t from = rig.bus.log().size();
    const std::size_t written = rig.tags.history().size();
    (void)run_engine(rig.engine, rig.clock, 2 * SECOND);
    const std::vector<LoggedRequest> read_back = rig.reads(from, 1);
    ASSERT_EQ(read_back.size(), 1U);
    ASSERT_EQ(read_back[0].time_ns, 1450 * MILLISECOND);  // between the two
    const auto after = std::span(rig.tags.history()).subspan(written);
    EXPECT_TRUE(std::none_of(after.begin(), after.end(),
                             [](const RecordingTags::Logged& logged) {
                                 return logged.device == 0 &&
                                        logged.point == 0 &&
                                        logged.written.quality ==
                                            tag::Quality::GOOD;
                             }))
        << "the value read before the read-back was published after it";
}

TEST(EngineReadBack, AReplacedReadBackLeavesTheSchedulerWithItsTicket) {
    // The re-check of PR 225, (a): the read-back of write 1, on unit 2, is
    // handed and held by unit 2's pacing (2 s); write 2 on unit 1 runs
    // first and replaces it. Its ticket leaves the scheduler with it, so
    // with write 2's read-back handed the scheduler holds one, and a third
    // write, which the queue of one admits, is not BUSY.
    CompiledChannel channel = two_unit_channel();
    channel.max_pending_writes = 1;
    channel.devices[1].pacing.min_request_interval_ns = 2 * SECOND;
    Rig rig(std::move(channel));
    rig.bus.map(2, 0, 0, 199);
    rig.start();
    const std::size_t from = rig.bus.log().size();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    rig.engine.add_order(rig.order(2, 6, 6));
    rig.run_for(200 * MILLISECOND);  // past the write interval
    ASSERT_EQ(rig.host.ends.size(), 2U);
    ASSERT_EQ(rig.host.ends.back().answer, Answer{});
    for (int wake = 0; wake < 3; ++wake) {
        (void)rig.engine.step();  // the worker woken: write 2's read-back
    }
    rig.engine.add_order(rig.order(3, 7, 7));
    rig.run_for(3 * SECOND);
    ASSERT_EQ(rig.host.ends.size(), 3U);
    EXPECT_EQ(rig.host.ends.back().answer, Answer{});
    // Write 1's read-back was never sent; write 2's was, once.
    EXPECT_EQ(rig.reads_of_unit(from, 2), 1U);
}

TEST(EngineReadBack, ARefusedReadBackIsDroppedAndNeverSpins) {
    // The re-check of PR 225, (b): the scheduler refuses a read-back it
    // would not serve, here a feedback device disabled after the write
    // armed it (the scheduler reads the same configuration). The entry is
    // dropped at the refusal, so the worker does not spin.
    CompiledChannel channel = two_unit_channel();
    channel.devices[0].outputs[0].settle_ns = 300 * MILLISECOND;
    Rig rig(std::move(channel));
    rig.bus.map(2, 0, 0, 199);
    rig.start();
    rig.engine.add_order(rig.order(1, 5, 5));
    rig.run_for(100 * MILLISECOND);
    ASSERT_EQ(rig.host.ends.size(), 1U);
    rig.channel.devices[1].enabled = false;  // armed, then refused
    const std::size_t from = rig.bus.log().size();
    const std::size_t steps =
        run_engine(rig.engine, rig.clock, rig.clock.monotonic_ns() + SECOND);
    EXPECT_LT(steps, 10U);
    EXPECT_EQ(rig.bus.log().size(), from);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
