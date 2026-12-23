// The command thread's logic (driver interface contract 2.4, 8.1, 8.2, 8.8,
// 8.9; decisions D-150, D-151): a request to an order or an answer, check
// 10, the outcome's release or commit, the rate's reference and its
// resets, and the results' retry and drop, with a fake result queue and
// fake tag reads.

#include "../src/command_core.h"
#include "../src/command_link.h"
#include "hold_fail_safe.h"

#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t NOW = 1'000'000'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::int64_t MILLISECOND = 1'000'000;
constexpr std::int64_t WALL = 1'700'000'000'000'000'000;
constexpr std::uint32_t SPEED = 100;  // the setpoint's target tag
constexpr std::uint32_t LEVEL = 101;  // a read-only, polled point
constexpr std::uint32_t NOTHING = 999;

TagReading good_int(std::int64_t value) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_INT64;
    reading.value.value = std::bit_cast<std::uint64_t>(value);
    reading.value.quality = SCADA_QUALITY_GOOD;
    return reading;
}

TagReading good_float(double value) {
    TagReading reading{.code = SCADA_OK};
    reading.value.type = SCADA_TYPE_FLOAT64;
    reading.value.value = std::bit_cast<std::uint64_t>(value);
    reading.value.quality = SCADA_QUALITY_GOOD;
    return reading;
}

// `reading` as updated at `update_mono_ns`.
TagReading updated_at(TagReading reading, std::int64_t update_mono_ns) {
    reading.value.update_mono_ns = update_mono_ns;
    return reading;
}

class Reads final : public CommandReads {
public:
    TagReading mode_reading = good_int(2);  // MANUAL
    TagReading panel_reading{};
    TagReading target_reading{};  // not found

    TagReading mode(const CompiledOutput& /*output*/) noexcept override {
        return mode_reading;
    }
    TagReading panel(const CompiledOutput& /*output*/) noexcept override {
        return panel_reading;
    }
    TagReading target(const CompiledOutput& /*output*/) noexcept override {
        return target_reading;
    }
};

// Records every post; answers each with the next code given, else OK.
class Results final : public ResultPort {
public:
    std::vector<std::pair<std::size_t, scada_write_result>> posted;
    std::deque<int> codes;
    int attempts = 0;

    int post(std::size_t source,
             const scada_write_result& result) noexcept override {
        ++attempts;
        int code = SCADA_OK;
        if (!codes.empty()) {
            code = codes.front();
            codes.pop_front();
        }
        if (code == SCADA_OK) {
            posted.emplace_back(source, result);
        }
        return code;
    }
};

// One channel of `capacity` orders, one device: a FLOAT64 setpoint (raw
// int16, gain 0.1), its output direct, and a read-only point, both polled
// each second; the device's time-out is the default 1 s.
CompiledConfig make_config(std::size_t capacity, WriteLimits limits) {
    CompiledChannel channel;
    channel.name = "c";
    channel.max_pending_writes = capacity;
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "fast", .period_ns = SECOND});
    CompiledDevice device;
    device.name = "pump";
    CompiledPoint speed;
    speed.name = "speed";
    speed.access = Access::RW;
    speed.poll_group = 0;
    speed.rules.tag_type = tag::TagType::FLOAT64;
    speed.rules.raw_kind = RawKind::SIGNED;
    speed.rules.scale = ScaleRule{.gain = 0.1};
    speed.write_limits = limits;
    CompiledPoint level;
    level.name = "level";
    level.access = Access::RO;
    level.poll_group = 0;
    device.points.push_back(std::move(speed));
    device.points.push_back(std::move(level));
    // The polled points' requests, which a READ_NOW sends (D-183).
    device.plan.requests = {Request{.points = {0}},
                            Request{.first = 1, .points = {1}}};
    device.plan.by_group = {{0, 1}};
    device.outputs.push_back(
        CompiledOutput{.name = "pump.speed_cmd",
                       .point = 0,
                       .kind = OutputKind::SETPOINT,
                       .limits = OutputLimits{.min = float64_value(0.0),
                                              .max = float64_value(100.0)},
                       .raw_width = 16,
                       .fail_safe = test::HOLD_FAIL_SAFE});
    channel.devices.push_back(std::move(device));
    CompiledConfig config;
    config.channels.push_back(std::move(channel));
    return config;
}

struct Rig {
    explicit Rig(std::size_t capacity = 2, WriteLimits limits = {})
        : config(make_config(capacity, limits)),
          link(capacity, 1),
          core(config, std::span<OrderLink* const>(links), reads, results) {
        EXPECT_TRUE(link.open(-1).ok());
        link.device(0).publish(DeviceStatus::RUNNING);
        core.add_target(
            SPEED,
            TargetRef{.channel = 0, .device = 0, .point = 0, .output = 0});
        core.add_target(
            LEVEL,
            TargetRef{
                .channel = 0, .device = 0, .point = 1, .output = NO_OUTPUT});
    }

    CompiledOutput& output() {
        return config.channels[0].devices[0].outputs[0];
    }

    // The worker's side: takes an order and answers it.
    bool answer_next(bool sent = false,
                     std::uint8_t status = SCADA_RESULT_REJECTED,
                     Reason reason = Reason::NOT_SUPPORTED,
                     std::int64_t last_sent_ns = NOW) {
        Order order{};
        if (!link.take_order(order)) {
            return false;
        }
        last_order = order;
        return link.answer(Outcome{.ticket = order.ticket,
                                   .slot = order.slot,
                                   .cell = order.cell,
                                   .status = status,
                                   .sent = sent,
                                   .reason = static_cast<std::uint16_t>(reason),
                                   .sent_ns = NOW,
                                   .last_sent_ns = last_sent_ns});
    }

    // In this order: `core` borrows everything before it.
    CompiledConfig config;
    OrderLink link;
    std::array<OrderLink*, 1> links{&link};
    Reads reads;
    Results results;
    CommandCore core;
    Order last_order{};
};

scada_write_request direct(double value, std::uint32_t handle = SPEED,
                           std::uint8_t source = SCADA_SOURCE_OPERATOR) {
    scada_write_request request{};
    request.request_id = 41;
    request.target_handle = handle;
    request.operation = SCADA_OP_DIRECT;
    request.source = source;
    request.value_type = SCADA_TYPE_FLOAT64;
    request.value = std::bit_cast<std::uint64_t>(value);
    request.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
    request.expiry_mono_ns = NOW + (10 * SECOND);
    return request;
}

std::int32_t code_of(Reason reason) {
    return protocol_error(reason);
}

TEST(CommandCore, ARequestThatPassesIsAnOrderAndItsOutcomeIsItsResult) {
    Rig rig;
    rig.core.take(3, direct(12.5), NOW, WALL);
    EXPECT_TRUE(rig.results.posted.empty());  // no answer before the outcome
    EXPECT_EQ(rig.core.in_flight(), 1U);
    ASSERT_TRUE(rig.answer_next());
    EXPECT_EQ(rig.last_order.device, 0U);
    EXPECT_EQ(rig.last_order.point, 0U);
    EXPECT_EQ(rig.last_order.output, 0U);
    EXPECT_EQ(rig.last_order.request.request_id, 41U);
    EXPECT_EQ(rig.last_order.value.kind, RawKind::SIGNED);
    EXPECT_EQ(rig.last_order.value.pattern, 125U);  // 12.5 at gain 0.1
    rig.core.collect(NOW, WALL + 5);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    const auto& [source, result] = rig.results.posted[0];
    EXPECT_EQ(source, 3U);
    EXPECT_EQ(result.request_id, 41U);
    EXPECT_EQ(result.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(result.protocol_error, code_of(Reason::NOT_SUPPORTED));
    EXPECT_EQ(result.completed_time_ns, WALL + 5);
    EXPECT_EQ(rig.core.in_flight(), 0U);
    EXPECT_TRUE(rig.core.take_posted());
    EXPECT_FALSE(rig.core.take_posted());
}

TEST(CommandCore, AFailedCheckIsAnsweredAtOnceWithNoOrder) {
    Rig rig;
    rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);  // check 2
    rig.core.take(0, direct(500.0), NOW, WALL);         // check 4
    rig.reads.mode_reading = good_int(1);               // AUTO
    rig.core.take(0, direct(1.0), NOW, WALL);           // check 5
    ASSERT_EQ(rig.results.posted.size(), 3U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::UNKNOWN_TARGET));
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
    EXPECT_EQ(rig.results.posted[2].second.status, SCADA_RESULT_NOT_AUTHORISED);
    Order order{};
    EXPECT_FALSE(rig.link.take_order(order));
}

TEST(CommandCore, Check8ReadsTheStateTheWorkerPublished) {
    Rig rig;
    rig.link.device(0).publish(DeviceStatus::DEMOTED);
    rig.core.take(0, direct(1.0), NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::DEVICE_UNAVAILABLE));
}

TEST(CommandCore, Check10AFullChannelIsBusy) {
    Rig rig(1);
    rig.core.take(0, direct(1.0), NOW, WALL);
    rig.core.take(0, direct(2.0), NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::BUSY));
    // Once the outcome is read, there is room again.
    ASSERT_TRUE(rig.answer_next());
    rig.core.collect(NOW, WALL);
    rig.core.take(0, direct(3.0), NOW, WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, ABusyRequestGivesItsReservationBack) {
    // Room for three writes a day, one order in flight at a time: each
    // BUSY request passed check 9 and must release what it reserved, or
    // the fourth is refused by the limits, not by check 10.
    Rig rig(1, WriteLimits{.max_per_day = 3});
    rig.core.take(0, direct(1.0), NOW, WALL);  // in flight, reserved
    for (int request = 0; request < 3; ++request) {
        rig.core.take(0, direct(2.0), NOW, WALL);
    }
    ASSERT_EQ(rig.results.posted.size(), 3U);
    for (const auto& [source, result] : rig.results.posted) {
        EXPECT_EQ(result.protocol_error, code_of(Reason::BUSY));
    }
}

TEST(CommandCore, AnOutcomeWithNothingSentReleasesItsReservation) {
    Rig rig(1, WriteLimits{.max_per_day = 1});
    rig.core.take(0, direct(1.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(false));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, direct(2.0), NOW, WALL);  // the day has room again
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AnOutcomeWithAByteSentCountsTheWrite) {
    Rig rig(1, WriteLimits{.max_per_day = 1});
    rig.core.take(0, direct(1.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    // After the first request's expiry: a reservation would have ended,
    // the counted write still holds the day.
    rig.core.take(0, direct(2.0), NOW + (11 * SECOND), WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[0].second.status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::RATE_LIMITED));
}

TEST(CommandCore, AWriteSentAndNotAnsweredCountsAgainstTheMinimumInterval) {
    // The write is counted at its first byte, whatever its answer (#402): a
    // write that timed out after a byte left may have executed. Within
    // `min_interval` of that byte the next request is refused; after it,
    // the next one goes.
    Rig rig(1, WriteLimits{.min_interval_ns = 5 * SECOND});
    rig.core.take(0, direct(1.0), NOW, WALL);
    ASSERT_TRUE(
        rig.answer_next(true, SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, direct(2.0), NOW + SECOND, WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[0].second.status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::RATE_LIMITED));
    EXPECT_EQ(rig.core.in_flight(), 0U);
    rig.core.take(0, direct(2.0), NOW + (6 * SECOND), WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

// A source and the mode its requests need (check 5).
struct SourceInMode {
    std::uint8_t source;
    std::int64_t mode;
};
constexpr std::array<SourceInMode, 3> EVERY_SOURCE{
    SourceInMode{.source = SCADA_SOURCE_OPERATOR, .mode = 2},
    SourceInMode{.source = SCADA_SOURCE_REMOTE, .mode = 3},
    SourceInMode{.source = SCADA_SOURCE_AUTO, .mode = 1}};

TEST(CommandCore, EverySourcesWriteCountsAtItsFirstByteSent) {
    // DI conformance test 27: whichever the source, a write with nothing
    // sent gives its room back and a write with a byte sent is counted.
    for (const SourceInMode from : EVERY_SOURCE) {
        Rig rig(1, WriteLimits{.max_per_day = 1});
        rig.reads.mode_reading = good_int(from.mode);
        rig.core.take(0, direct(1.0, SPEED, from.source), NOW, WALL);
        ASSERT_TRUE(rig.answer_next(false));  // nothing sent
        rig.core.collect(NOW, WALL);
        rig.core.take(0, direct(2.0, SPEED, from.source), NOW, WALL);
        ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
        rig.core.collect(NOW, WALL);
        ASSERT_EQ(rig.results.posted.size(), 2U) << int{from.source};
        EXPECT_EQ(rig.results.posted[1].second.status, SCADA_RESULT_OK);
    }
}

// After a write counted from `counted`, a request from every source is
// over the limit, and nothing more goes out.
::testing::AssertionResult every_source_over_after(SourceInMode counted) {
    Rig rig(1, WriteLimits{.max_per_day = 1});
    rig.reads.mode_reading = good_int(counted.mode);
    rig.core.take(0, direct(1.0, SPEED, counted.source), NOW, WALL);
    if (!rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE)) {
        return ::testing::AssertionFailure() << "no order";
    }
    rig.core.collect(NOW, WALL);
    for (const SourceInMode over : EVERY_SOURCE) {
        rig.reads.mode_reading = good_int(over.mode);
        rig.core.take(0, direct(2.0, SPEED, over.source), NOW + SECOND, WALL);
        if (rig.results.posted.back().second.protocol_error !=
            code_of(Reason::RATE_LIMITED)) {
            return ::testing::AssertionFailure()
                   << "not over the limit from " << int{over.source};
        }
    }
    Order order{};
    if (rig.results.posted.size() != 1U + EVERY_SOURCE.size() ||
        rig.link.take_order(order)) {
        return ::testing::AssertionFailure() << "a request went out";
    }
    return ::testing::AssertionSuccess();
}

TEST(CommandCore, TheLimitRefusesTheRequestOverItFromEverySource) {
    // DI conformance test 27: the limit is the output's. A write counted
    // from one source puts every source over it, AUTO and REMOTE as the
    // operator.
    for (const SourceInMode counted : EVERY_SOURCE) {
        EXPECT_TRUE(every_source_over_after(counted))
            << "counted from " << int{counted.source};
    }
}

TEST(CommandCore, AReadNowIsAnOrderOfItsPointWithNoOutput) {
    Rig rig(1, WriteLimits{.max_per_day = 1});
    scada_write_request read_now{};
    read_now.request_id = 9;
    read_now.target_handle = LEVEL;
    read_now.operation = SCADA_OP_READ_NOW;
    read_now.source = SCADA_SOURCE_OPERATOR;
    read_now.user_id = 1;
    read_now.expiry_mono_ns = NOW + SECOND;
    rig.core.take(0, read_now, NOW, WALL);
    ASSERT_TRUE(rig.answer_next());
    EXPECT_EQ(rig.last_order.point, 1U);
    EXPECT_EQ(rig.last_order.output, NO_OUTPUT);
    rig.core.collect(NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 9U);
}

// A point of local I/O has no poll plan (13.2; D-335): the scan reads every
// input each cycle, so a READ_NOW of one is an order, and one of an output's
// point is refused, whatever a plan would say.
TEST(CommandCore, AReadNowOfAScannedPointNeedsNoPlan) {
    Rig rig(2);
    rig.config.channels[0].devices[0].plan = {};
    rig.core.add_target(LEVEL, TargetRef{.channel = 0,
                                         .device = 0,
                                         .point = 1,
                                         .output = NO_OUTPUT,
                                         .scanned = true});
    rig.core.add_target(SPEED, TargetRef{.channel = 0,
                                         .device = 0,
                                         .point = 0,
                                         .output = 0,
                                         .scanned = true});
    scada_write_request read_now{};
    read_now.request_id = 9;
    read_now.target_handle = LEVEL;
    read_now.operation = SCADA_OP_READ_NOW;
    read_now.source = SCADA_SOURCE_OPERATOR;
    read_now.user_id = 1;
    read_now.expiry_mono_ns = NOW + SECOND;
    rig.core.take(0, read_now, NOW, WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    EXPECT_TRUE(rig.results.posted.empty());
    read_now.request_id = 10;
    read_now.target_handle = SPEED;
    rig.core.take(0, read_now, NOW, WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 10U);
    EXPECT_EQ(rig.results.posted[0].second.status, SCADA_RESULT_REJECTED);
}

TEST(CommandCore, AReadNowWithBytesSentIsNoWrite) {
    // A READ_NOW reserves nothing at check 9, so its outcome counts
    // nothing, sent or not.
    Rig rig(1, WriteLimits{.max_per_day = 1});
    scada_write_request read_now{};
    read_now.request_id = 9;
    read_now.target_handle = SPEED;  // readable and polled
    read_now.operation = SCADA_OP_READ_NOW;
    read_now.source = SCADA_SOURCE_OPERATOR;
    read_now.user_id = 1;
    read_now.expiry_mono_ns = NOW + SECOND;
    rig.core.take(0, read_now, NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, direct(2.0), NOW + 1, WALL);  // the day has room
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

// --- The rate's reference (D-150, D-151) ------------------------------------

// The setpoint at 10 per second, AUTO, its target GOOD at 50.
Rig& rated(Rig& rig) {
    rig.output().limits.rate = 10.0;
    rig.reads.mode_reading = good_int(1);
    rig.reads.target_reading = good_float(50.0);
    return rig;
}

scada_write_request automatic(double value) {
    return direct(value, SPEED, SCADA_SOURCE_AUTO);
}

TEST(CommandCore, AnAcceptedValueIsTheNextRequestsReference) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);  // from 50, 1 s
    // 10 ms later, from the accepted 50: 0.1 at most.
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

TEST(CommandCore, AWriteNotExecutedResetsTheReference) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(false));  // nothing sent
    rig.core.collect(NOW, WALL);
    // The first-write rule again: from the GOOD 50, 1 s.
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AnOutcomeWithNothingSentResetsTheReferenceWhateverItsStatus) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(false, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AReferenceThatNoLongerHoldsIsDroppedForGood) {
    // The mode leaves AUTO and comes back: the reference went with the
    // first request that saw the change, refused or not.
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.reads.mode_reading = good_int(2);  // MANUAL: AUTO is refused
    rig.core.take(0, automatic(50.0), NOW, WALL);
    rig.reads.mode_reading = good_int(1);
    // From the GOOD 50, 1 s, not from the old reference, 10 ms.
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AWriteSentAndNotAcceptedMayHaveExecuted) {
    // D-180 (the committee on 6b, MUST 5): an outcome of which something
    // was sent, refused, timed out or PARTIAL, may have executed. It waits
    // for its readback as an OK does and never resets the reference to the
    // value before: 50.5 10 ms after 50 is a step of 0.5 from the 50 (0.1
    // allowed), not from the GOOD 50 by the first-write rule (10).
    const std::array<std::pair<std::uint8_t, Reason>, 3> ends{{
        {SCADA_RESULT_DEVICE_ERROR, Reason::DEVICE_FAULT},
        {SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE},
        {SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL},
    }};
    for (const auto& [status, reason] : ends) {
        Rig rig(2);
        rated(rig);
        rig.core.take(0, automatic(50.0), NOW, WALL);
        ASSERT_TRUE(rig.answer_next(true, status, reason));
        rig.core.collect(NOW, WALL);
        rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
        EXPECT_EQ(rig.core.in_flight(), 0U) << static_cast<int>(reason);
        EXPECT_EQ(rig.results.posted.back().second.protocol_error,
                  code_of(Reason::INVALID_VALUE));
    }
}

TEST(CommandCore, AnExecutedWriteKeepsTheReference) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

TEST(CommandCore, ADeviceThatChangedStateResetsTheReference) {
    // A restart or a lost connection moves the device's epoch.
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    rig.link.device(0).publish(DeviceStatus::INITIALISING);
    rig.link.device(0).publish(DeviceStatus::RUNNING);
    rig.core.take(0, automatic(50.5), NOW + (SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 2U);
}

TEST(CommandCore, AChangeOfModeResetsTheReference) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    rig.reads.mode_reading = good_int(3);  // REMOTE
    rig.core.take(0, direct(50.5, SPEED, SCADA_SOURCE_REMOTE),
                  NOW + (SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 2U);
}

TEST(CommandCore, AValueWrittenFromOutsideResetsTheReference) {
    // The readback showed the 50 executed; then the target reads GOOD 40,
    // with nothing in flight: from 40, 1 s.
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    // A request that sees the readback, refused by the rate.
    rig.reads.target_reading = updated_at(good_float(50.0), NOW + 1);
    rig.core.take(0, automatic(60.0), NOW + (SECOND / 100), WALL);
    rig.reads.target_reading = updated_at(good_float(40.0), NOW + 2);
    rig.core.take(0, automatic(45.0), NOW + (2 * SECOND / 100), WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    EXPECT_EQ(rig.results.posted.size(), 2U);
}

// Review M3: a probe at 10 per second, the target GOOD at 50. 55 is
// accepted from 50 (1 s); 45, 10 ms later, is a step of 10 from the 55.
TEST(CommandCore, AReadbackNotCaughtUpWithAnOrderInFlightIsNoOutsideChange) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(55.0), NOW, WALL);
    rig.core.take(0, automatic(45.0), NOW + (SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AReadbackNotCaughtUpWithAnExecutedWriteIsNoOutsideChange) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(55.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(45.0), NOW + (SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

TEST(CommandCore, AnExecutedWriteNotShownOutlivesALaterWriteNotExecuted) {
    // 55 executed, not shown yet; 55.05 admitted and not executed. The
    // device may still be on its way to 55: 45 stays a step from there.
    // The target was last updated before the write (NB2: the new
    // reference keeps the executed write's outcome time).
    Rig rig(2);
    rated(rig);
    rig.reads.target_reading = updated_at(good_float(50.0), NOW - 1);
    rig.core.take(0, automatic(55.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(55.05), NOW + (SECOND / 100), WALL);
    ASSERT_TRUE(rig.answer_next(false));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(45.0), NOW + (2 * SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 3U);
    EXPECT_EQ(rig.results.posted[2].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

TEST(CommandCore, AWriteNotExecutedKeepsTheReferenceOfAnotherInFlight) {
    Rig rig(3);
    rated(rig);
    rig.core.take(0, automatic(55.0), NOW, WALL);
    rig.core.take(0, automatic(55.05), NOW + (SECOND / 100), WALL);
    ASSERT_TRUE(rig.answer_next(false));  // the first, not executed
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(45.0), NOW + (2 * SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[1].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

// Reviews NB1, NB2: the mark of an executed write ends at a fresh
// readback, one updated after the outcome was read, or at the fallback:
// here no `max_age`, so the poll period (1 s) plus three time-outs (1 s,
// two retries), 4 s after the outcome. After the fallback any GOOD
// readback decides.

// The probes' first write: AUTO `value` from the GOOD 50 (1 s at 10/s),
// executed, its outcome read at NOW.
void executed(Rig& rig, double value) {
    rated(rig);
    rig.core.take(0, automatic(value), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
}

void expect_refused_as_invalid(const Rig& rig, std::size_t posted) {
    ASSERT_EQ(rig.results.posted.size(), posted);
    EXPECT_EQ(rig.results.posted.back().second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

TEST(CommandCore, AnOutsideChangeAfterAShownWriteResetsTheReference) {
    // 55 executed and read back, no request between; then the device is
    // set to 20 locally. An hour later 100 is a step of 80 from 20.
    Rig rig(2);
    executed(rig, 55.0);
    rig.reads.target_reading = good_float(55.0);
    rig.reads.target_reading = good_float(20.0);
    rig.core.take(0, automatic(100.0), NOW + (3600 * SECOND), WALL);
    expect_refused_as_invalid(rig, 2);
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

TEST(CommandCore, AnOutsideChangeAfterAWriteReadBackRoundedResetsTheReference) {
    // 55.05 executed, read back as its raw step rounds it; 100 s later the
    // device is set to 0 from outside: 55 is a step of 55 from 0.
    Rig rig(2);
    executed(rig, 55.05);
    rig.reads.target_reading = good_float(55.1);
    rig.reads.target_reading = good_float(0.0);
    rig.core.take(0, automatic(55.0), NOW + (100 * SECOND), WALL);
    expect_refused_as_invalid(rig, 2);
}

TEST(CommandCore, AWriteTheDeviceNeverShowsEndsAtItsBound) {
    // 60 executed; the device clamps it to 58 and never shows 60. 100 s
    // later 75 is a step of 17 from the 58, not of 15 from the 60.
    Rig rig(2);
    executed(rig, 60.0);
    rig.reads.target_reading = good_float(58.0);
    rig.core.take(0, automatic(75.0), NOW + (100 * SECOND), WALL);
    expect_refused_as_invalid(rig, 2);
}

TEST(CommandCore, AReadbackBehindWithinTheBoundKeepsTheReference) {
    // 55 executed; 1.5 s later, within the 4 s fallback, the target still
    // reads 50, not updated since. 64 is a step of 9 from the 55 in 1.5 s (15
    // allowed), not of 14 from the 50 (10).
    Rig rig(2);
    executed(rig, 55.0);
    rig.core.take(0, automatic(64.0), NOW + (3 * SECOND / 2), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

// What 55.06 reads back as once the device holds it: the raw 551 through
// the gain 0.1, 55.1, not the 55.06 asked for.
double held_55_06() {
    const ScaleRule scale{.gain = 0.1};
    const std::optional<WriteValue> held =
        to_raw_value(WriteRules{.tag_type = tag::TagType::FLOAT64,
                                .raw_kind = RawKind::SIGNED,
                                .raw_width = 16,
                                .scale = &scale},
                     float64_value(55.06));
    EXPECT_TRUE(held.has_value());
    return held ? held->written.f : 0.0;
}

TEST(CommandCore, AWriteReadBackAsTheDeviceHoldsItConfirmsTheReference) {
    // The readback of 55.06 at 55.1 confirms it, and 100 s later 80 is a
    // step from the reference (1000 allowed), not of 24.9 from the 55.1
    // by the first-write rule (10).
    Rig rig(2);
    executed(rig, 55.06);
    ASSERT_NE(held_55_06(), 55.06);
    rig.reads.target_reading = good_float(held_55_06());
    rig.core.take(0, automatic(80.0), NOW + (100 * SECOND), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, ASetpointsOrderCarriesTheValueTheDeviceHolds) {
    // 8.10, Q5: a wo target's tag shows what the device holds after the
    // write, 55.1 for 55.06 at a gain of 0.1, not the value requested (the
    // review of PR 225, item 3).
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(55.06), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    ASSERT_NE(held_55_06(), 55.06);
    EXPECT_EQ(rig.last_order.value.written.type, tag::TagType::FLOAT64);
    EXPECT_EQ(rig.last_order.value.written.f, held_55_06());
}

TEST(CommandCore, AChangeAfterAConfirmedRoundedWriteIsAnOutsideChange) {
    // 55.06 confirmed by a fresh readback at 55.1; then the target is
    // updated to 40: a change from outside, so 45 is from 40 (1 s).
    Rig rig(2);
    executed(rig, 55.06);
    rig.reads.target_reading =
        updated_at(good_float(held_55_06()), NOW + (SECOND / 200));
    rig.core.take(0, automatic(70.0), NOW + (SECOND / 100), WALL);
    expect_refused_as_invalid(rig, 2);  // the rate; the readback seen
    rig.reads.target_reading =
        updated_at(good_float(40.0), NOW + (3 * SECOND / 200));
    rig.core.take(0, automatic(45.0), NOW + (2 * SECOND / 100), WALL);
    EXPECT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AWriteNotExecutedAfterTheBoundResetsTheReference) {
    // 55 executed; the target reads BAD, so nothing confirms or resets.
    // 5 s later, past the fallback, 60 is admitted and not executed:
    // nothing holds the reference, and with the target BAD the first-write
    // rule refuses 60.05.
    Rig rig(2);
    executed(rig, 55.0);
    rig.reads.target_reading.value.quality = SCADA_QUALITY_BAD;
    rig.core.take(0, automatic(60.0), NOW + (5 * SECOND), WALL);
    ASSERT_TRUE(rig.answer_next(false));
    rig.core.collect(NOW + (5 * SECOND), WALL);
    rig.core.take(0, automatic(60.05), NOW + (5 * SECOND) + (SECOND / 100),
                  WALL);
    expect_refused_as_invalid(rig, 3);
}

TEST(CommandCore, AReadbackDelayedByRetriesIsNoOutsideChange) {
    // Review NB2's probe: poll 100 ms, time-out 100 ms. 55 executed; 250
    // ms later the poll is still retried and the target still reads the
    // 50 of before the write: 45 is a step of 10 in 250 ms, refused. The
    // 50 is updated at the outcome's read itself, which is not after it.
    Rig rig(2);
    rig.config.channels[0].poll_groups[0].period_ns = SECOND / 10;
    rig.config.channels[0].devices[0].failure.timeout_ns = SECOND / 10;
    executed(rig, 55.0);
    rig.reads.target_reading = updated_at(good_float(50.0), NOW);
    rig.core.take(0, automatic(45.0), NOW + (SECOND / 4), WALL);
    expect_refused_as_invalid(rig, 2);
}

TEST(CommandCore, ADelayedFreshReadbackOfTheValueHeldConfirmsIt) {
    // 55.06 executed; 3 s later, within the fallback, a poll reads 55.1:
    // the value held. 80 is a step of 24.94 from the reference in 3 s (30
    // allowed), not of 24.9 from the 55.1 by the first-write rule (10).
    Rig rig(2);
    executed(rig, 55.06);
    rig.reads.target_reading =
        updated_at(good_float(held_55_06()), NOW + (3 * SECOND) - 1);
    rig.core.take(0, automatic(80.0), NOW + (3 * SECOND), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AFreshReadbackOfAnotherValueResetsTheReference) {
    // 55 executed; 100 ms later a poll reads 50, updated after the
    // outcome: the device did not take it. 45 is from 50 (1 s).
    Rig rig(2);
    executed(rig, 55.0);
    rig.reads.target_reading = updated_at(good_float(50.0), NOW + 1);
    rig.core.take(0, automatic(45.0), NOW + (SECOND / 10), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AFreshReadbackConfirmsTheWriteForALaterWriteNotExecuted) {
    // 55.06 executed and read back fresh as the value held, 55.1:
    // confirmed. 55.11, admitted and not executed, then leaves nothing to
    // hold the reference; with the target BAD the first-write rule refuses
    // 55.15.
    Rig rig(2);
    executed(rig, 55.06);
    rig.reads.target_reading = updated_at(good_float(held_55_06()), NOW + 1);
    rig.core.take(0, automatic(55.11), NOW + (SECOND / 100), WALL);
    ASSERT_TRUE(rig.answer_next(false));
    rig.core.collect(NOW + (SECOND / 100), WALL);
    rig.reads.target_reading.value.quality = SCADA_QUALITY_BAD;
    rig.core.take(0, automatic(55.15), NOW + (2 * SECOND / 100), WALL);
    expect_refused_as_invalid(rig, 3);
}

// A write that timed out after its first byte (8.10): it may have executed.
void timed_out(Rig& rig, double value) {
    rated(rig);
    rig.core.take(0, automatic(value), NOW, WALL);
    ASSERT_TRUE(
        rig.answer_next(true, SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    rig.core.collect(NOW, WALL);
}

TEST(CommandCore, ATimedOutWriteIsConfirmedByTheNextPollsReading) {
    // The lead's Q-d: a time-out that closed the connection has no
    // read-back; the next poll after the reconnect, updated after the last
    // send, is the readback. Here it shows the value held: confirmed, and
    // 100 s later 80 is a step from the reference, not from the 55.1.
    Rig rig(2);
    timed_out(rig, 55.06);
    rig.reads.target_reading =
        updated_at(good_float(held_55_06()), NOW + (SECOND / 2));
    rig.core.take(0, automatic(80.0), NOW + (100 * SECOND), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, ATimedOutWriteNotExecutedIsResetByTheNextPollsReading) {
    // The next poll reads 50, updated after the last send: the device did
    // not take the 55. 45 is from 50 (1 s).
    Rig rig(2);
    timed_out(rig, 55.0);
    rig.reads.target_reading = updated_at(good_float(50.0), NOW + 1);
    rig.core.take(0, automatic(45.0), NOW + (SECOND / 10), WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AnOldReadbackOfTheValueConfirmsNothing) {
    // The target read 55 before 55 was written. That reading is not the
    // write's readback: the mark stays, and keeps the reference of 55.05,
    // admitted and not executed; 55.1 is a step of 0.05 from it in 10 ms.
    Rig rig(2);
    rated(rig);
    rig.reads.target_reading = updated_at(good_float(55.0), NOW - 1);
    rig.core.take(0, automatic(55.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    rig.core.take(0, automatic(55.05), NOW + (SECOND / 100), WALL);
    ASSERT_TRUE(rig.answer_next(false));
    rig.core.collect(NOW + (SECOND / 100), WALL);
    rig.reads.target_reading.value.quality = SCADA_QUALITY_BAD;
    rig.core.take(0, automatic(55.1), NOW + (2 * SECOND / 100), WALL);
    EXPECT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, MaxAgeIsTheFallback) {
    // A `max_age` of 500 ms replaces the 4 s: 55 executed, the target not
    // updated. At 400 ms 45 is a step from the 55 (4 allowed), refused; at
    // 600 ms the mark is over, the 50 differs, and 45 is from 50 (1 s).
    for (const std::int64_t after : {4 * SECOND / 10, 6 * SECOND / 10}) {
        Rig rig(2);
        rig.config.channels[0].devices[0].points[0].rules.max_age_ns =
            SECOND / 2;
        executed(rig, 55.0);
        rig.core.take(0, automatic(45.0), NOW + after, WALL);
        EXPECT_EQ(rig.core.in_flight(), after < SECOND / 2 ? 0U : 1U) << after;
    }
}

TEST(CommandCore, TheFallbacksOwnInstantStillWaits) {
    // The bound is inclusive: at the fallback, 4 s after the outcome, the
    // mark holds and 90 is a step of 35 from the 55 (40 allowed); 1 ns
    // later the 50 decides, and 90 is a step of 40 from it (10 allowed).
    for (const std::int64_t late : {std::int64_t{0}, std::int64_t{1}}) {
        Rig rig(2);
        executed(rig, 55.0);
        rig.core.take(0, automatic(90.0), NOW + (4 * SECOND) + late, WALL);
        EXPECT_EQ(rig.core.in_flight(), late == 0 ? 1U : 0U) << late;
    }
}

// Review M2: a READ_NOW writes nothing, so its outcome leaves the output's
// reference alone.
TEST(CommandCore, AReadNowLeavesTheOutputsReference) {
    Rig rig(2);
    rated(rig);
    rig.core.take(0, automatic(50.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW, WALL);
    scada_write_request read_now = automatic(0.0);
    read_now.operation = SCADA_OP_READ_NOW;
    read_now.request_id = 9;
    rig.core.take(0, read_now, NOW, WALL);
    ASSERT_TRUE(rig.answer_next());
    EXPECT_EQ(rig.last_order.output, NO_OUTPUT);
    rig.core.collect(NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[1].second.request_id, 9U);
    rig.core.take(0, automatic(55.0), NOW + (SECOND / 100), WALL);
    ASSERT_EQ(rig.results.posted.size(), 3U);
    EXPECT_EQ(rig.results.posted[2].second.protocol_error,
              code_of(Reason::INVALID_VALUE));
}

// Review S5: the reference stores the mode the checks read, read once.
class CountedReads final : public CommandReads {
public:
    explicit CountedReads(CommandReads& reads) : reads_(&reads) {}
    [[nodiscard]] int modes() const { return modes_; }
    [[nodiscard]] int targets() const { return targets_; }
    TagReading mode(const CompiledOutput& output) noexcept override {
        ++modes_;
        return reads_->mode(output);
    }
    TagReading panel(const CompiledOutput& output) noexcept override {
        return reads_->panel(output);
    }
    TagReading target(const CompiledOutput& output) noexcept override {
        ++targets_;
        return reads_->target(output);
    }

private:
    CommandReads* reads_;
    int modes_ = 0;
    int targets_ = 0;
};

TEST(CommandCore, ARequestReadsEachTagOnce) {
    CompiledConfig config = make_config(2, {});
    config.channels[0].devices[0].outputs[0].limits.rate = 10.0;
    OrderLink link(2, 1);
    ASSERT_TRUE(link.open(-1).ok());
    link.device(0).publish(DeviceStatus::RUNNING);
    std::array<OrderLink*, 1> links{&link};
    Reads reads;
    reads.mode_reading = good_int(1);
    reads.target_reading = good_float(50.0);
    CountedReads counted(reads);
    Results results;
    CommandCore core(config, std::span<OrderLink* const>(links), counted,
                     results);
    core.add_target(
        SPEED, TargetRef{.channel = 0, .device = 0, .point = 0, .output = 0});
    core.take(0, automatic(50.0), NOW, WALL);  // check 5, the first write
    EXPECT_EQ(counted.modes(), 1);
    EXPECT_EQ(counted.targets(), 1);
    core.take(0, automatic(50.0), NOW + SECOND, WALL);  // and the reference
    EXPECT_EQ(counted.modes(), 2);
    EXPECT_EQ(counted.targets(), 2);
    EXPECT_EQ(core.in_flight(), 2U);
}

// A reference of 50, its device's epoch 4, the mode AUTO.
bool holds(std::uint64_t epoch, const TagReading& mode,
           const TagReading& target, bool settling = false) {
    const RateReference reference{
        .accepted = {.value = float64_value(50.0), .at_ns = NOW},
        .expected = float64_value(50.0),
        .epoch = 4,
        .mode_bits = 1};
    return reference_holds(reference, epoch, mode, target,
                           tag::TagType::FLOAT64, settling);
}

TEST(CommandCore, AReferenceHoldsWhileNothingChanged) {
    const TagReading mode = good_int(1);
    EXPECT_TRUE(holds(4, mode, good_float(50.0)));
    // A target that is not GOOD says nothing of a change.
    TagReading bad = good_float(10.0);
    bad.value.quality = SCADA_QUALITY_BAD;
    EXPECT_TRUE(holds(4, mode, bad));
    EXPECT_TRUE(holds(4, mode, TagReading{}));
    // Review S1: GOOD with TIME_UNCERTAIN is not GOOD here, and keeps it.
    TagReading uncertain = good_float(10.0);
    uncertain.value.quality_flags = SCADA_FLAG_TIME_UNCERTAIN;
    EXPECT_TRUE(holds(4, mode, uncertain));
}

TEST(CommandCore, AReferenceGoesWithAChangeOfTheDeviceOrTheMode) {
    const TagReading mode = good_int(1);
    EXPECT_FALSE(holds(5, mode, good_float(50.0)));
    EXPECT_FALSE(holds(4, good_int(3), good_float(50.0)));
    TagReading unread = good_int(1);
    unread.code = SCADA_E_NOT_FOUND;
    EXPECT_FALSE(holds(4, unread, good_float(50.0)));
    // Settling or not (review M3).
    EXPECT_FALSE(holds(5, mode, good_float(50.0), true));
    EXPECT_FALSE(holds(4, good_int(3), good_float(50.0), true));
}

TEST(CommandCore, AReferenceGoesWithAnotherValueUnlessSettling) {
    const TagReading mode = good_int(1);
    EXPECT_FALSE(holds(4, mode, good_float(50.5)));
    // #197: a target its driver wrote without a device time is GOOD too.
    TagReading local = good_float(50.5);
    local.value.quality_flags = SCADA_FLAG_LOCAL_TIME;
    EXPECT_FALSE(holds(4, mode, local));
    local.value.value = std::bit_cast<std::uint64_t>(50.0);
    EXPECT_TRUE(holds(4, mode, local));
    // Review M3: settling, another GOOD value is a readback behind.
    EXPECT_TRUE(holds(4, mode, good_float(50.5), true));
}

// --- Results (8.8) ----------------------------------------------------------

TEST(CommandCore, AResultRefusedAsFullIsPostedAgainAtTheNextWake) {
    Rig rig;
    rig.results.codes = {SCADA_E_FULL, SCADA_E_FULL};
    rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);
    EXPECT_EQ(rig.core.held(), 1U);
    EXPECT_FALSE(rig.core.take_posted());
    rig.core.retry(NOW + 1);  // still full
    EXPECT_EQ(rig.core.held(), 1U);
    rig.core.retry(NOW + 2);
    EXPECT_EQ(rig.core.held(), 0U);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::UNKNOWN_TARGET));
    EXPECT_TRUE(rig.core.take_posted());
    EXPECT_EQ(rig.core.answers_dropped(), 0U);
}

TEST(CommandCore, AResultNotPostedByTheRequestsExpiryIsDropped) {
    Rig rig;
    rig.results.codes = {SCADA_E_FULL};
    scada_write_request request = direct(1.0, NOTHING);
    request.expiry_mono_ns = NOW + SECOND;
    rig.core.take(0, request, NOW, WALL);
    rig.core.retry(NOW + SECOND);  // at the expiry: still posted
    EXPECT_EQ(rig.results.posted.size(), 1U);
    rig.results.codes = {SCADA_E_FULL};
    rig.core.take(0, request, NOW, WALL);
    const int attempts = rig.results.attempts;
    rig.core.retry(NOW + SECOND + 1);  // after it: dropped, not posted
    EXPECT_EQ(rig.results.attempts, attempts);
    EXPECT_EQ(rig.core.held(), 0U);
    EXPECT_EQ(rig.core.answers_dropped(), 1U);
}

TEST(CommandCore, AnyOtherRefusalOfAResultIsDroppedAtOnce) {
    Rig rig;
    rig.results.codes = {SCADA_E_PEER_DOWN};
    rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);
    EXPECT_EQ(rig.core.held(), 0U);
    EXPECT_EQ(rig.core.answers_dropped(), 1U);
    rig.results.codes = {SCADA_E_FULL, SCADA_E_INVALID};
    rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);
    rig.core.retry(NOW + 1);
    EXPECT_EQ(rig.core.held(), 0U);
    EXPECT_EQ(rig.core.answers_dropped(), 2U);
}

TEST(CommandCore, AResultBeyondTheHeldOnesIsDropped) {
    // Review S4: RETRY_CAPACITY results held; the next FULL one is
    // counted, not held (the reserve does not grow).
    Rig rig;
    rig.results.codes.assign(RETRY_CAPACITY + 1, SCADA_E_FULL);
    for (std::size_t request = 0; request <= RETRY_CAPACITY; ++request) {
        rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);
    }
    EXPECT_EQ(rig.core.held(), RETRY_CAPACITY);
    EXPECT_EQ(rig.core.answers_dropped(), 1U);
}

// --- The stop (D-151) ----------------------------------------------------

// Two orders queued to the worker, none answered, then the stop.
Rig& stopped_with_two_orders(Rig& rig) {
    scada_write_request first = direct(1.0);
    first.request_id = 1;
    scada_write_request second = direct(2.0);
    second.request_id = 2;
    rig.core.take(0, first, NOW, WALL);
    rig.core.take(1, second, NOW, WALL);
    EXPECT_EQ(rig.core.in_flight(), 2U);
    rig.core.abandon(NOW, WALL + 1);
    return rig;
}

::testing::AssertionResult aborted(const scada_write_result& result) {
    if (result.status == SCADA_RESULT_ABORTED &&
        result.protocol_error == code_of(Reason::NOT_STARTED) &&
        result.completed_time_ns == WALL + 1) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "status " << int{result.status} << ", protocol_error "
           << result.protocol_error;
}

// --- Slice 6b-2 (D-181) ---------------------------------------------------

TEST(CommandCore, AnOrderCarriesItsTicketEpochListAndValue) {
    // The epoch of the state check 8 read, the list a setpoint sends, and
    // its raw value: 12.3 at gain 0.1 is 123 in 16 bits.
    Rig rig(2);
    rig.link.device(0).publish(DeviceStatus::RUNNING, 9);
    rig.core.take(0, direct(12.3), NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    EXPECT_NE(order.ticket, 0U);
    EXPECT_EQ(order.epoch, 9U);
    EXPECT_EQ(order.list, OrderList::VALUE);
    EXPECT_EQ(order.value.pattern, 123U);
    EXPECT_EQ(order.value.width, 16U);
}

TEST(CommandCore, EveryDispatchHasATicketOfItsOwn) {
    // MUST 8: the same slot, used again, gets a new ticket.
    Rig rig(1);
    rig.core.take(0, direct(1.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next());
    const std::uint64_t first = rig.last_order.ticket;
    rig.core.collect(NOW, WALL);
    rig.core.take(0, direct(2.0), NOW, WALL);
    ASSERT_TRUE(rig.answer_next());
    EXPECT_EQ(rig.last_order.slot, 0U);
    EXPECT_NE(rig.last_order.ticket, first);
}

TEST(CommandCore, AnOutcomeOfAnotherTicketEndsNothing) {
    // MUST 8: an outcome is matched by its dispatch's ticket, not by its
    // slot or its request's id.
    Rig rig(2);
    rig.core.take(0, direct(1.0), NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    ASSERT_TRUE(rig.link.answer(Outcome{.ticket = order.ticket + 1,
                                        .slot = order.slot,
                                        .cell = order.cell,
                                        .status = SCADA_RESULT_OK}));
    rig.core.collect(NOW, WALL);
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(rig.core.in_flight(), 1U);
}

TEST(CommandCore, AnOrderTheWorkerClaimedIsAnsweredWithItsOutcomeAtTheStop) {
    // DI 10 step 3 (the lead's ruling on 6b-2; D-181): the worker claimed
    // the first at its first byte; the stop's first part answers only the
    // second, which it claims before any byte. The first's outcome, posted
    // after, is its answer: OK.
    Rig rig(2);
    scada_write_request first = direct(1.0);
    first.request_id = 1;
    scada_write_request second = direct(2.0);
    second.request_id = 2;
    rig.core.take(0, first, NOW, WALL);
    rig.core.take(0, second, NOW, WALL);
    Order claimed{};
    ASSERT_TRUE(rig.link.take_order(claimed));
    ASSERT_TRUE(rig.link.claim(claimed.cell, claimed.sequence));
    rig.core.stop_taking(NOW, WALL + 1);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 2U);
    EXPECT_TRUE(aborted(rig.results.posted[0].second));
    EXPECT_EQ(rig.core.in_flight(), 1U);
    Order queued{};
    ASSERT_TRUE(rig.link.take_order(queued));
    EXPECT_FALSE(rig.link.claim(queued.cell, queued.sequence));  // stopped
    ASSERT_TRUE(rig.link.answer(Outcome{.ticket = claimed.ticket,
                                        .slot = claimed.slot,
                                        .cell = claimed.cell,
                                        .status = SCADA_RESULT_OK,
                                        .sent = true,
                                        .sent_ns = NOW,
                                        .last_sent_ns = NOW}));
    rig.core.collect(NOW, WALL + 2);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[1].second.request_id, 1U);
    EXPECT_EQ(rig.results.posted[1].second.status, SCADA_RESULT_OK);
    rig.core.abandon(NOW, WALL + 3);
    EXPECT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.core.unanswered(), 0U);
}

TEST(CommandCore, AnOrderWhoseOutcomeDoesNotComeByTheEndStaysUnanswered) {
    // 9.3 (D-181): the worker claimed it and posted nothing before the end
    // of the stop (stuck past the budget): no answer, its reservation
    // counted as a write that may have been sent.
    Rig rig(2, WriteLimits{.max_per_day = 1});
    rig.core.take(0, direct(1.0), NOW, WALL);
    Order claimed{};
    ASSERT_TRUE(rig.link.take_order(claimed));
    ASSERT_TRUE(rig.link.claim(claimed.cell, claimed.sequence));
    rig.core.stop_taking(NOW, WALL + 1);
    rig.core.abandon(NOW, WALL + 1);
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(rig.core.unanswered(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

TEST(CommandCore, AReadbackIsFreshAfterTheLastStepWasSent) {
    // Q4, D-181: the write's last step left at +5 ms, its outcome was read
    // at +10 ms; the target read 40 at +7 ms. That reading came after the
    // write: a change from outside, which resets the reference, so 55.05
    // is a first write from 40 and refused. Read at +3 ms, before the
    // write left, it is no readback, and 55.05 is a step from 55.
    for (const std::int64_t read_at : {3 * MILLISECOND, 7 * MILLISECOND}) {
        Rig rig(2);
        rated(rig);
        rig.core.take(0, automatic(55.0), NOW, WALL);
        ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE,
                                    NOW + (5 * MILLISECOND)));
        rig.core.collect(NOW + (10 * MILLISECOND), WALL);
        rig.reads.target_reading = updated_at(good_float(40.0), NOW + read_at);
        rig.core.take(0, automatic(55.05), NOW + (20 * MILLISECOND), WALL);
        EXPECT_EQ(rig.core.in_flight(), read_at < 5 * MILLISECOND ? 1U : 0U)
            << read_at;
    }
}

TEST(CommandCore, TheStopAnswersEveryOrderInFlightAborted) {
    Rig rig(2);
    stopped_with_two_orders(rig);
    EXPECT_EQ(rig.core.in_flight(), 0U);
    EXPECT_TRUE(rig.core.take_posted());
    ASSERT_EQ(rig.results.posted.size(), 2U);
    // Each to its own source.
    EXPECT_EQ(rig.results.posted[0].first, 0U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 1U);
    EXPECT_TRUE(aborted(rig.results.posted[0].second));
    EXPECT_EQ(rig.results.posted[1].first, 1U);
    EXPECT_EQ(rig.results.posted[1].second.request_id, 2U);
    EXPECT_TRUE(aborted(rig.results.posted[1].second));
}

TEST(CommandCore, TheStopPostsTheOutcomesTheWorkersPostedFirst) {
    // Review M1: an outcome posted and not yet collected when the stop
    // comes is that order's answer, not ABORTED.
    Rig rig(2);
    scada_write_request first = direct(1.0);
    first.request_id = 1;
    scada_write_request second = direct(2.0);
    second.request_id = 2;
    rig.core.take(0, first, NOW, WALL);
    rig.core.take(0, second, NOW, WALL);
    ASSERT_TRUE(rig.answer_next());  // the first's, not collected
    rig.core.abandon(NOW, WALL + 1);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::NOT_SUPPORTED));
    EXPECT_EQ(rig.results.posted[1].second.request_id, 2U);
    EXPECT_TRUE(aborted(rig.results.posted[1].second));
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

TEST(CommandCore, TheStopReleasesTheReservations) {
    // Check 9 passes again, and only check 10 refuses (the worker never
    // answered, so the link is still full). Kept reservations would
    // answer RATE_LIMITED.
    Rig rig(2, WriteLimits{.max_per_day = 2});
    stopped_with_two_orders(rig);
    rig.core.take(0, direct(3.0), NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 3U);
    EXPECT_EQ(rig.results.posted[2].second.protocol_error,
              code_of(Reason::BUSY));
}

TEST(CommandCore, TheStopPostsOnceAndWaitsForNothing) {
    // The ABORTED answer refused FULL is held, as any result before the
    // end of the stop (D-181); at the end every result held gets one last
    // post, and one refused then is counted.
    Rig rig;
    rig.results.codes = {SCADA_E_FULL};
    rig.core.take(0, direct(1.0, NOTHING), NOW, WALL);  // held
    rig.core.take(0, direct(2.0), NOW, WALL);           // in flight
    ASSERT_EQ(rig.core.held(), 1U);
    rig.results.codes = {SCADA_E_FULL, SCADA_OK, SCADA_E_FULL};
    rig.core.abandon(NOW, WALL);
    EXPECT_EQ(rig.core.held(), 0U);
    EXPECT_EQ(rig.core.in_flight(), 0U);
    EXPECT_EQ(rig.core.answers_dropped(), 1U);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.protocol_error,
              code_of(Reason::UNKNOWN_TARGET));
}

TEST(CommandCore, AnOrdersOutcomeEndsItOnce) {
    Rig rig;
    rig.core.take(0, direct(1.0), NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    const Outcome outcome{
        .ticket = order.ticket, .slot = order.slot, .cell = order.cell};
    ASSERT_TRUE(rig.link.answer(outcome));
    ASSERT_TRUE(rig.link.answer(outcome));  // a broken worker's second
    rig.core.collect(NOW, WALL);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

// Review S2: the stop ended the order; the worker's late outcome is
// ignored, no second answer and no second release or commit.
TEST(CommandCore, AnOutcomeAfterTheStopIsIgnored) {
    Rig rig(2, WriteLimits{.max_per_day = 1});
    rig.core.take(0, direct(1.0), NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    rig.core.abandon(NOW, WALL + 1);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    ASSERT_TRUE(rig.link.answer(Outcome{.ticket = order.ticket,
                                        .slot = order.slot,
                                        .cell = order.cell,
                                        .status = SCADA_RESULT_OK,
                                        .sent = true,
                                        .sent_ns = NOW}));
    rig.core.collect(NOW, WALL + 2);
    EXPECT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 0U);
    // The day's one write was not committed by the late outcome.
    rig.core.take(0, direct(2.0), NOW + 1, WALL);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    EXPECT_EQ(rig.results.posted.size(), 1U);
}

// Review S3: every channel's outcomes are collected. Two channels as
// make_config's one; SPEED is the first's setpoint, LEVEL the second's.
CompiledConfig two_channels() {
    CompiledConfig config = make_config(1, {});
    config.channels.push_back(std::move(make_config(1, {}).channels[0]));
    config.channels[1].name = "d";
    return config;
}

struct TwoChannels {
    TwoChannels()
        : config(two_channels()),
          first(1, 1),
          second(1, 1),
          core(config, std::span<OrderLink* const>(links), reads, results) {
        EXPECT_TRUE(first.open(-1).ok());
        EXPECT_TRUE(second.open(-1).ok());
        first.device(0).publish(DeviceStatus::RUNNING);
        second.device(0).publish(DeviceStatus::RUNNING);
        core.add_target(SPEED, TargetRef{.channel = 0, .output = 0});
        core.add_target(LEVEL, TargetRef{.channel = 1, .output = 0});
    }

    // Each worker answers the order it has; false if one has none.
    bool answer_both() {
        for (OrderLink* link : links) {
            Order order{};
            if (!link->take_order(order) ||
                !link->answer(Outcome{.ticket = order.ticket,
                                      .slot = order.slot,
                                      .cell = order.cell})) {
                return false;
            }
        }
        return true;
    }

    CompiledConfig config;
    OrderLink first;
    OrderLink second;
    std::array<OrderLink*, 2> links{&first, &second};
    Reads reads;
    Results results;
    CommandCore core;
};

TEST(CommandCore, TheOutcomesOfEveryChannelAreCollected) {
    TwoChannels rig;
    scada_write_request one = direct(1.0);
    one.request_id = 1;
    scada_write_request two = direct(2.0, LEVEL);
    two.request_id = 2;
    rig.core.take(0, one, NOW, WALL);
    rig.core.take(0, two, NOW, WALL);
    ASSERT_EQ(rig.core.in_flight(), 2U);
    ASSERT_TRUE(rig.answer_both());
    rig.core.collect(NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 2U);
    EXPECT_EQ(rig.results.posted[0].second.request_id, 1U);
    EXPECT_EQ(rig.results.posted[1].second.request_id, 2U);
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

TEST(CommandCore, AnOutcomeOfNoSlotIsIgnored) {
    Rig rig;
    ASSERT_TRUE(rig.link.answer(Outcome{.slot = 77}));
    rig.core.collect(NOW, WALL);
    EXPECT_TRUE(rig.results.posted.empty());
}

// --- Selections (8.6; D-184) ---------------------------------------------

// Records the unasked ends of selections the core reports (Q6).
class Ended final : public SelectionLog {
public:
    std::vector<std::pair<std::size_t, SelectionEnd>> ends;

    void selection_ended(std::size_t output, const CompiledOutput& /*compiled*/,
                         SelectionEnd why,
                         std::int64_t /*now_ns*/) noexcept override {
        ends.emplace_back(output, why);
    }
};

// The setpoint's output made `sbo`, its selections 5 s long, the mode tag
// MANUAL with change count 3, and the ends logged into `ended`.
struct SboRig : Rig {
    SboRig() {
        output().model = ControlModel::SBO;
        output().select_timeout_ns = 5 * SECOND;
        reads.mode_reading.value.change_count = 3;
        core.set_selection_log(&ended);
    }
    // A request of the operator 1 on the setpoint: `operation` with
    // `value`, request id `request_id`, naming SELECT `names`.
    void send(std::uint8_t operation, double value, std::uint64_t request_id,
              std::uint64_t names = 0, std::int64_t at_ns = NOW,
              std::uint32_t user = 1) {
        scada_write_request request = direct(value);
        request.operation = operation;
        request.request_id = request_id;
        request.select_request_id = names;
        request.user_id = user;
        request.expiry_mono_ns = at_ns + (10 * SECOND);
        if (operation == SCADA_OP_CANCEL) {
            request.value_type = 0;
            request.value = 0;
        }
        core.take(0, request, at_ns, WALL);
    }
    [[nodiscard]] scada_write_result last() const {
        return results.posted.back().second;
    }

    Ended ended;
};

TEST(CommandCoreSelect, ASelectIsAnsweredOkAndItsOperateIsTheOrder) {
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    ASSERT_EQ(rig.results.posted.size(), 1U);  // no device I/O
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.core.in_flight(), 0U);
    EXPECT_EQ(rig.core.selections_made(), 1U);
    rig.send(SCADA_OP_OPERATE, 12.5, 6, 5, NOW + SECOND);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(rig.last_order.value.pattern, 125U);  // as a DIRECT would
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::OPERATE), 1U);
    // The selection is over: a second OPERATE names none.
    rig.send(SCADA_OP_OPERATE, 12.5, 7, 5, NOW + (2 * SECOND));
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
    EXPECT_TRUE(rig.ended.ends.empty());  // nobody's unasked end
}

TEST(CommandCoreSelect, ASecondSelectAndADirectAreRefusedWhileItIsLive) {
    // Rules 1 and 4. A REMOTE selection in REMOTE mode: a REMOTE DIRECT
    // passes checks 3 to 6 and is refused SELECTED. (An AUTO DIRECT needs
    // the mode AUTO, which ends the selection first: Q4.)
    SboRig rig;
    rig.reads.mode_reading = good_int(3);  // REMOTE
    rig.reads.mode_reading.value.change_count = 3;
    scada_write_request select = direct(12.5, SPEED, SCADA_SOURCE_REMOTE);
    select.operation = SCADA_OP_SELECT;
    select.request_id = 5;
    rig.core.take(0, select, NOW, WALL);
    ASSERT_EQ(rig.last().status, SCADA_RESULT_OK);
    select.request_id = 6;
    rig.core.take(0, select, NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::ALREADY_SELECTED));
    rig.core.take(0, direct(20.0, SPEED, SCADA_SOURCE_REMOTE), NOW, WALL);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::SELECTED));
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

TEST(CommandCoreSelect, TheSelectionEndsAtItsTimeoutAndIsLogged) {
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    EXPECT_EQ(rig.core.sweep(NOW + SECOND), NOW + (5 * SECOND));
    EXPECT_TRUE(rig.ended.ends.empty());
    // One nanosecond before: live; at the timeout: over (one predicate).
    rig.send(SCADA_OP_SELECT, 12.5, 6, 0, NOW + (5 * SECOND) - 1);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::ALREADY_SELECTED));
    EXPECT_FALSE(rig.core.sweep(NOW + (5 * SECOND)).has_value());
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0],
              std::make_pair(std::size_t{0}, SelectionEnd::TIMEOUT));
    rig.send(SCADA_OP_OPERATE, 12.5, 7, 5, NOW + (5 * SECOND));
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
}

TEST(CommandCoreSelect, ATimedOutSelectionIsNotActedOnBeforeTheSweep) {
    // The live predicate at every use: an OPERATE at the timeout, before
    // any sweep, names no selection.
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.send(SCADA_OP_OPERATE, 12.5, 6, 5, NOW + (5 * SECOND));
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
    EXPECT_EQ(rig.core.in_flight(), 0U);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::TIMEOUT), 1U);
}

TEST(CommandCoreSelect, AModeChangeOwnerDownOrRestartEndsIt) {
    // Q4, B1, each seen by the sweep and logged (Q6).
    const auto ended_by = [](const std::function<void(SboRig&)>& change) {
        SboRig rig;
        rig.send(SCADA_OP_SELECT, 12.5, 5);
        change(rig);
        (void)rig.core.sweep(NOW + SECOND);
        return rig.ended.ends.empty() ? SelectionEnd::NONE
                                      : rig.ended.ends.back().second;
    };
    EXPECT_EQ(ended_by([](SboRig&) {}), SelectionEnd::NONE);
    EXPECT_EQ(ended_by([](SboRig& rig) {
                  rig.reads.mode_reading.value.change_count = 5;  // and back
              }),
              SelectionEnd::MODE_CHANGE);
    EXPECT_EQ(ended_by([](SboRig& rig) {
                  rig.reads.mode_reading.value.quality = SCADA_QUALITY_BAD;
                  rig.reads.mode_reading.value.quality_flags =
                      SCADA_FLAG_OWNER_DOWN;
              }),
              SelectionEnd::OWNER_DOWN);
    EXPECT_EQ(ended_by([](SboRig& rig) {
                  rig.link.device(0).publish(DeviceStatus::INITIALISING);
                  rig.link.device(0).publish(DeviceStatus::RUNNING);
              }),
              SelectionEnd::DEVICE_RESTART);
}

TEST(CommandCoreSelect, AnOperateRefusedByItsChecksStillEndsTheSelection) {
    // Q2: the OPERATE names it and check 3 refuses it (the output is no
    // longer sbo): the selection is over all the same. An OPERATE refused
    // at check 4 with another value does not name it, and it stays.
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.send(SCADA_OP_OPERATE, 150.0, 6, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::INVALID_VALUE));
    rig.send(SCADA_OP_SELECT, 12.5, 7, 0, NOW + SECOND, 2);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::ALREADY_SELECTED));
    rig.output().model = ControlModel::DIRECT;
    rig.send(SCADA_OP_OPERATE, 12.5, 8, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::WRONG_CONTROL_MODEL));
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::OPERATE), 1U);
    rig.output().model = ControlModel::SBO;
    rig.send(SCADA_OP_OPERATE, 12.5, 9, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
}

TEST(CommandCoreSelect, AMismatchLeavesItLiveAndItsCancelEndsIt) {
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.send(SCADA_OP_OPERATE, 13.0, 6, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::SELECTION_MISMATCH));
    rig.send(SCADA_OP_CANCEL, 0.0, 7, 5, NOW + SECOND, 2);  // another user
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::SELECTION_MISMATCH));
    rig.send(SCADA_OP_CANCEL, 0.0, 8, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.last().protocol_error, 0);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::CANCEL), 1U);
    rig.send(SCADA_OP_CANCEL, 0.0, 9, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOTHING_TO_CANCEL));
}

TEST(CommandCoreSelect, ASelectWhileAWriteIsPendingIsBusy) {
    // B2: a DIRECT of the output is in flight.
    SboRig rig;
    rig.output().model = ControlModel::DIRECT;
    rig.core.take(0, direct(12.5), NOW, WALL);
    ASSERT_EQ(rig.core.in_flight(), 1U);
    rig.output().model = ControlModel::SBO;
    rig.send(SCADA_OP_SELECT, 12.5, 5, 0, NOW + MILLISECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::BUSY));
    ASSERT_TRUE(rig.answer_next(true, SCADA_RESULT_OK, Reason::NONE));
    rig.core.collect(NOW + (2 * MILLISECOND), WALL);
    rig.send(SCADA_OP_SELECT, 12.5, 6, 0, NOW + (3 * MILLISECOND));
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
}

TEST(CommandCoreSelect, TheWaitForATimeoutIsRoundedUpToTheMillisecond) {
    // The committee on slice 7: never a wake before the timeout.
    EXPECT_EQ(wait_ms_until(NOW + MILLISECOND, NOW, 1000), 1);
    EXPECT_EQ(wait_ms_until(NOW + MILLISECOND + 1, NOW, 1000), 2);
    EXPECT_EQ(wait_ms_until(NOW + 1, NOW, 1000), 1);
    EXPECT_EQ(wait_ms_until(NOW, NOW, 1000), 0);
    EXPECT_EQ(wait_ms_until(NOW - 1, NOW, 1000), 0);
    EXPECT_EQ(wait_ms_until(NOW + (5 * SECOND), NOW, 1000), 1000);
    EXPECT_EQ(wait_ms_until(NOW + (5 * SECOND), NOW, 50), 50);
}

TEST(CommandCoreSelect, ASelectWhoseOkIsRefusedEndsItsSelection) {
    // The review of PR 229: the requester never learns the SELECT passed;
    // its selection ends there and then, logged, and a new SELECT passes.
    SboRig rig;
    rig.results.codes = {SCADA_E_INVALID};
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(rig.core.answers_dropped(), 1U);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::ANSWER_LOST), 1U);
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0].second, SelectionEnd::ANSWER_LOST);
    rig.send(SCADA_OP_SELECT, 12.5, 6);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.last().protocol_error, 0);
}

TEST(CommandCoreSelect, ASelectWhoseOkIsDroppedAtItsExpiryEndsItsSelection) {
    // Held for a full queue and not posted by the request's expiry (8.8).
    SboRig rig;
    rig.results.codes = {SCADA_E_FULL, SCADA_E_FULL};
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    ASSERT_EQ(rig.core.held(), 1U);
    rig.core.retry(NOW + SECOND);  // still full: kept, and the selection
    EXPECT_EQ(rig.core.held(), 1U);
    EXPECT_TRUE(rig.ended.ends.empty());
    rig.core.retry(NOW + (10 * SECOND) + 1);  // past its expiry
    EXPECT_EQ(rig.core.held(), 0U);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::ANSWER_LOST), 1U);
}

TEST(CommandCoreSelect, ASelectWhoseOkIsPostedOnARetryKeepsItsSelection) {
    SboRig rig;
    rig.results.codes = {SCADA_E_FULL};
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.core.retry(NOW + SECOND);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_OK);
    rig.send(SCADA_OP_SELECT, 12.5, 6, 0, NOW + SECOND, 2);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::ALREADY_SELECTED));
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::ANSWER_LOST), 0U);
}

TEST(CommandCoreSelect, AnAnswerLostForAnEndedSelectionEndsNoLaterOne) {
    // Only the selection the SELECT made: here its OPERATE ended it and a
    // new one was made before the old OK was dropped.
    SboRig rig;
    rig.results.codes = {SCADA_E_FULL};
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.results.codes = {SCADA_E_FULL, SCADA_E_FULL};
    rig.send(SCADA_OP_CANCEL, 0.0, 6, 5);
    rig.results.codes = {SCADA_E_FULL, SCADA_E_FULL, SCADA_E_FULL};
    rig.send(SCADA_OP_SELECT, 12.5, 7);
    // The first SELECT's OK is refused; the CANCEL's and the second
    // SELECT's are posted.
    rig.results.codes = {SCADA_E_INVALID};
    rig.core.retry(NOW + SECOND);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::ANSWER_LOST), 0U);
    EXPECT_EQ(rig.core.selections_ended(SelectionEnd::CANCEL), 1U);
    rig.send(SCADA_OP_SELECT, 12.5, 8, 0, NOW + SECOND, 2);  // 7 is live
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::ALREADY_SELECTED));
}

TEST(CommandCoreSelect, ASelectOnADeviceNotConnectedMakesNoSelection) {
    // The review of PR 229: COMM_FAIL, nothing made.
    SboRig rig;
    rig.link.device(0).publish(DeviceStatus::CONNECTING);
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    EXPECT_EQ(rig.last().status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::COMM_FAIL));
    EXPECT_EQ(rig.core.selections_made(), 0U);
}

TEST(CommandCoreSelect, AReloadEndsEverySelection) {
    SboRig rig;
    rig.send(SCADA_OP_SELECT, 12.5, 5);
    rig.core.clear_selections(NOW + SECOND);
    ASSERT_EQ(rig.ended.ends.size(), 1U);
    EXPECT_EQ(rig.ended.ends[0].second, SelectionEnd::RELOAD);
    rig.send(SCADA_OP_OPERATE, 12.5, 6, 5, NOW + SECOND);
    EXPECT_EQ(rig.last().protocol_error, code_of(Reason::NOT_SELECTED));
}

// DI 9.2 step 7 (the lead's ruling on slice 9, Q4; D-213): every order
// carries the generation it was taken in; an outcome of another one is
// dropped and counted, never answered, and leaves the order in flight.
TEST(CommandCore, AnOutcomeOfAnotherGenerationIsDroppedAndCounted) {
    constexpr std::uint32_t GENERATION = 7;
    Rig rig;
    rig.core.set_generation(GENERATION);
    rig.core.take(0, direct(12.5), NOW, WALL);
    Order order{};
    ASSERT_TRUE(rig.link.take_order(order));
    EXPECT_EQ(order.generation, GENERATION);
    ASSERT_TRUE(rig.link.answer(Outcome{.ticket = order.ticket,
                                        .generation = GENERATION - 1,
                                        .slot = order.slot,
                                        .cell = order.cell,
                                        .status = SCADA_RESULT_OK}));
    rig.core.collect(NOW, WALL);
    EXPECT_TRUE(rig.results.posted.empty());
    EXPECT_EQ(rig.core.stale_outcomes(), 1U);
    EXPECT_EQ(rig.core.in_flight(), 1U);
    // Its own generation's outcome is answered.
    ASSERT_TRUE(rig.link.answer(Outcome{.ticket = order.ticket,
                                        .generation = GENERATION,
                                        .slot = order.slot,
                                        .cell = order.cell,
                                        .status = SCADA_RESULT_OK}));
    rig.core.collect(NOW, WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    EXPECT_EQ(rig.results.posted[0].second.status, SCADA_RESULT_OK);
    EXPECT_EQ(rig.core.stale_outcomes(), 1U);
}

// DI 9.2 step 1: a request handed over while the generation retires is
// never dispatched; it is answered ABORTED NOT_STARTED.
TEST(CommandCore, ARequestTakenWhileRetiringIsAbortedNotStarted) {
    Rig rig;
    rig.core.abort_retiring(2, direct(12.5), WALL);
    ASSERT_EQ(rig.results.posted.size(), 1U);
    const auto& [source, result] = rig.results.posted[0];
    EXPECT_EQ(source, 2U);
    EXPECT_EQ(result.request_id, 41U);
    EXPECT_EQ(result.status, SCADA_RESULT_ABORTED);
    EXPECT_EQ(result.protocol_error, code_of(Reason::NOT_STARTED));
    Order order{};
    EXPECT_FALSE(rig.link.take_order(order));
    EXPECT_EQ(rig.core.in_flight(), 0U);
}

// The stamp is the generation's number, never 0, and a number an order's
// 32 bits cannot hold is refused (Q4).
TEST(OrderGeneration, IsTheNumberAndNeverZero) {
    constexpr std::uint64_t MAX = std::numeric_limits<std::uint32_t>::max();
    EXPECT_EQ(order_generation(0), std::nullopt);
    EXPECT_EQ(order_generation(1), std::optional<std::uint32_t>(1));
    EXPECT_EQ(order_generation(MAX), std::optional<std::uint32_t>(MAX));
    EXPECT_EQ(order_generation(MAX + 1), std::nullopt);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver::detail
