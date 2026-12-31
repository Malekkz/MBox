// The checks of a write request on the command thread (driver interface
// contract 8.2, checks 2 to 9; conformance test 21: each check fails a
// request with its status and reason; decision D-150).

#include "scada/driver/command_check.h"
#include "hold_fail_safe.h"

#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

constexpr std::int64_t NOW = 1'000'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::int64_t DAY = 86'400 * SECOND;

// The mode tag and panel input as the test sets them; counts its reads.
class Reads final : public CommandReads {
public:
    TagReading mode_reading =
        good_int(static_cast<std::int64_t>(OutputMode::MANUAL));
    TagReading panel_reading = good_bool(false);
    TagReading target_reading{};  // not found
    int mode_reads = 0;
    int panel_reads = 0;
    int target_reads = 0;

    static TagReading good_int(std::int64_t value) {
        TagReading reading{.code = SCADA_OK};
        reading.value.type = SCADA_TYPE_INT64;
        reading.value.value = std::bit_cast<std::uint64_t>(value);
        reading.value.quality = SCADA_QUALITY_GOOD;
        return reading;
    }
    static TagReading good_float(double value) {
        TagReading reading{.code = SCADA_OK};
        reading.value.type = SCADA_TYPE_FLOAT64;
        reading.value.value = std::bit_cast<std::uint64_t>(value);
        reading.value.quality = SCADA_QUALITY_GOOD;
        return reading;
    }
    static TagReading good_bool(bool value) {
        TagReading reading{.code = SCADA_OK};
        reading.value.type = SCADA_TYPE_BOOL;
        reading.value.value = value ? 1 : 0;
        reading.value.quality = SCADA_QUALITY_GOOD;
        return reading;
    }

    TagReading mode(const CompiledOutput& /*output*/) noexcept override {
        ++mode_reads;
        return mode_reading;
    }
    TagReading panel(const CompiledOutput& /*output*/) noexcept override {
        ++panel_reads;
        return panel_reading;
    }
    TagReading target(const CompiledOutput& /*output*/) noexcept override {
        ++target_reads;
        return target_reading;
    }
};

CompiledPoint make_point(const char* name, Access access) {
    CompiledPoint point;
    point.name = name;
    point.access = access;
    return point;
}

// A device with one INT64 setpoint point (raw int16, gain 0.1), one BOOL
// point, one INT64 double point and one read-only point.
struct Rig {
    Rig() {
        CompiledPoint speed = make_point("speed", Access::RW);
        speed.rules.tag_type = tag::TagType::FLOAT64;
        speed.rules.raw_kind = RawKind::SIGNED;
        speed.rules.scale = ScaleRule{.gain = 0.1};
        speed.poll_group = 0;
        CompiledPoint run = make_point("run", Access::RW);
        run.rules.tag_type = tag::TagType::BOOL;
        run.rules.raw_kind = RawKind::BOOL;
        CompiledPoint breaker = make_point("cb", Access::RW);
        breaker.rules.tag_type = tag::TagType::INT64;
        breaker.rules.raw_kind = RawKind::UNSIGNED;
        CompiledPoint level = make_point("level", Access::RO);
        level.poll_group = 0;
        device.points.push_back(std::move(speed));
        device.points.push_back(std::move(run));
        device.points.push_back(std::move(breaker));
        device.points.push_back(std::move(level));
        // The polled points' requests, which a READ_NOW sends (D-183).
        device.plan.requests = {Request{.points = {0}},
                                Request{.first = 3, .points = {3}}};
        device.plan.by_group = {{0, 1}};
        setpoint =
            CompiledOutput{.name = "pump.speed_cmd",
                           .point = 0,
                           .kind = OutputKind::SETPOINT,
                           .limits = OutputLimits{.min = float64_value(0.0),
                                                  .max = float64_value(100.0)},
                           .raw_width = 16,
                           .fail_safe = test::HOLD_FAIL_SAFE};
        single = CompiledOutput{.name = "pump.run_cmd",
                                .point = 1,
                                .kind = OutputKind::SINGLE,
                                .raw_width = 1,
                                .fail_safe = test::HOLD_FAIL_SAFE};
        breaker_cmd = CompiledOutput{.name = "cb.cmd",
                                     .point = 2,
                                     .kind = OutputKind::DOUBLE,
                                     .model = ControlModel::SBO,
                                     .raw_width = 16,
                                     .fail_safe = test::HOLD_FAIL_SAFE};
    }

    [[nodiscard]] CheckTarget target(
        const CompiledOutput& output,
        DeviceStatus state = DeviceStatus::RUNNING) {
        return CheckTarget{
            .device = &device,
            .point = &device.points[output.point],
            .output = &output,
            .state = state,
            .limiter = &limiter,
            .accepted = accepted ? &*accepted : nullptr,
            .read_now = read_now_request(
                device.plan, static_cast<std::uint32_t>(output.point))};
    }

    CompiledDevice device;
    CompiledOutput setpoint;
    CompiledOutput single;
    CompiledOutput breaker_cmd;
    WriteLimiter limiter{WriteLimits{}};
    std::optional<AcceptedValue> accepted;
    Reads reads;
};

// The expiry of the tests' requests: long after anything they check.
constexpr std::int64_t LATER = 1'000 * DAY;

// A write reserved and sent at `at_ns`.
void count_write(WriteLimiter& limiter, std::int64_t at_ns) {
    ASSERT_TRUE(limiter.reserve(at_ns, LATER));
    limiter.commit(at_ns, LATER);
}

scada_write_request direct_float(double value,
                                 std::uint8_t source = SCADA_SOURCE_OPERATOR) {
    scada_write_request request{};
    request.request_id = 7;
    request.operation = SCADA_OP_DIRECT;
    request.source = source;
    request.value_type = SCADA_TYPE_FLOAT64;
    request.value = std::bit_cast<std::uint64_t>(value);
    request.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
    request.expiry_mono_ns = LATER;
    return request;
}

scada_write_request with(std::uint8_t operation, std::uint8_t type,
                         std::uint64_t value,
                         std::uint8_t source = SCADA_SOURCE_OPERATOR) {
    scada_write_request request = direct_float(0.0, source);
    request.operation = operation;
    request.value_type = type;
    request.value = value;
    return request;
}

constexpr Answer rejected(Reason reason) {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

TEST(CommandCheck, ReasonsPackWithTheirRawCode) {
    EXPECT_EQ(protocol_error(Reason::NONE), 0);
    EXPECT_EQ(protocol_error(Reason::UNKNOWN_TARGET), 10 << 16);
    EXPECT_EQ(protocol_error(Reason::DEVICE_FAULT, 0x1234),
              (31 << 16) | 0x1234);
    // A raw code wider than 16 bits is 0xFFFF (D-85).
    EXPECT_EQ(protocol_error(Reason::DEVICE_FAULT, 0x12345),
              (31 << 16) | 0xFFFF);
    EXPECT_EQ(protocol_error(Reason::LOCAL_AUTHORITY), 70 << 16);
}

TEST(CommandCheck, AValidSetpointIsAnOrderWithItsRawValue) {
    Rig rig;
    const CheckOutcome outcome = check_request(
        direct_float(12.5), rig.target(rig.setpoint), rig.reads, NOW);
    ASSERT_TRUE(outcome.order);
    EXPECT_EQ(outcome.value.raw.kind, RawKind::SIGNED);
    EXPECT_EQ(outcome.value.raw.pattern, 125U);  // 12.5 with gain 0.1 (8.4)
}

// --- Check 2: the target --------------------------------------------------

TEST(CommandCheck, Check2AnUnknownTargetIsRejected) {
    Rig rig;
    CheckTarget none = rig.target(rig.setpoint);
    none.output = nullptr;
    EXPECT_EQ(check_request(direct_float(1.0), none, rig.reads, NOW).answer,
              rejected(Reason::UNKNOWN_TARGET));
    none.device = nullptr;
    EXPECT_EQ(check_request(direct_float(1.0), none, rig.reads, NOW).answer,
              rejected(Reason::UNKNOWN_TARGET));
    // An output whose point is not resolved is no target either.
    CheckTarget pointless = rig.target(rig.setpoint);
    pointless.point = nullptr;
    EXPECT_EQ(
        check_request(direct_float(1.0), pointless, rig.reads, NOW).answer,
        rejected(Reason::UNKNOWN_TARGET));
    EXPECT_EQ(rig.reads.mode_reads, 0);  // the first failing check stops it
}

TEST(CommandCheck, Check2AReadNowNeedsAReadablePoint) {
    Rig rig;
    const scada_write_request read_now = with(SCADA_OP_READ_NOW, 0, 0);
    CheckTarget level = rig.target(rig.setpoint);
    level.output = nullptr;
    // The target carries the request found for its point at the start
    // (PR 219 S10).
    level.point = &rig.device.points[3];
    level.read_now = read_now_request(rig.device.plan, 3);
    EXPECT_TRUE(check_request(read_now, level, rig.reads, NOW).order);
    // The BOOL point is read by no planned request: nothing a READ_NOW
    // can send (8.14; the committee on 6b-3, Q1; D-183).
    level.point = &rig.device.points[1];
    level.read_now = read_now_request(rig.device.plan, 1);
    ASSERT_FALSE(level.read_now.has_value());
    EXPECT_EQ(check_request(read_now, level, rig.reads, NOW).answer,
              rejected(Reason::NOT_SUPPORTED));
    // A point of another device is none of this one's.
    const CompiledPoint stranger;
    level.point = &stranger;
    EXPECT_EQ(check_request(read_now, level, rig.reads, NOW).answer,
              rejected(Reason::UNKNOWN_TARGET));
}

// --- Check 3: the operation and the control model ---------------------------

TEST(CommandCheck, Check3SelectOperateAndCancelOnlyOnAnSboOutput) {
    Rig rig;
    for (const std::uint8_t operation :
         {SCADA_OP_SELECT, SCADA_OP_OPERATE, SCADA_OP_CANCEL}) {
        scada_write_request request = direct_float(1.0);
        request.operation = operation;
        EXPECT_EQ(
            check_request(request, rig.target(rig.setpoint), rig.reads, NOW)
                .answer,
            rejected(Reason::WRONG_CONTROL_MODEL))
            << int{operation};
    }
}

TEST(CommandCheck, Check3AnOperatorsDirectNeedsADirectOutput) {
    Rig rig;
    const scada_write_request close =
        with(SCADA_OP_DIRECT, SCADA_TYPE_INT64, 2);
    EXPECT_EQ(check_request(close, rig.target(rig.breaker_cmd), rig.reads, NOW)
                  .answer,
              rejected(Reason::WRONG_CONTROL_MODEL));
    // AUTO and REMOTE may write either.
    rig.reads.mode_reading = Reads::good_int(1);
    EXPECT_TRUE(check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_INT64, 2,
                                   SCADA_SOURCE_AUTO),
                              rig.target(rig.breaker_cmd), rig.reads, NOW)
                    .order);
}

// --- Check 4: the value -----------------------------------------------------

TEST(CommandCheck, Check4TheValueMustBeOfTheTagsType) {
    Rig rig;
    EXPECT_EQ(check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_INT64, 5),
                            rig.target(rig.setpoint), rig.reads, NOW)
                  .answer,
              rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4NaNAndInfinityAreRefusedBeforeTheLimits) {
    Rig rig;
    rig.setpoint.limits = OutputLimits{};  // no limit to stop it otherwise
    for (const double value : {std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()}) {
        EXPECT_EQ(check_request(direct_float(value), rig.target(rig.setpoint),
                                rig.reads, NOW)
                      .answer,
                  rejected(Reason::INVALID_VALUE));
    }
}

TEST(CommandCheck, Check4TheLimitsAndTheirRanges) {
    Rig rig;
    const auto check = [&](double value) {
        return check_request(direct_float(value), rig.target(rig.setpoint),
                             rig.reads, NOW);
    };
    EXPECT_TRUE(check(0.0).order);
    EXPECT_TRUE(check(100.0).order);
    EXPECT_EQ(check(-0.1).answer, rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(check(100.1).answer, rejected(Reason::INVALID_VALUE));
    rig.setpoint.limits.ranges = {
        ValueRange{.lo = float64_value(0.0), .hi = float64_value(10.0)},
        ValueRange{.lo = float64_value(50.0), .hi = float64_value(60.0)}};
    EXPECT_TRUE(check(55.0).order);
    EXPECT_EQ(check(20.0).answer, rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4AnIntegerLimitIsComparedExactly) {
    // A UINT64 above 2^53 is not rounded to a double: 2^53 + 1 is above a
    // maximum of 2^53.
    Rig rig;
    CompiledPoint& counter = rig.device.points[2];
    counter.rules.tag_type = tag::TagType::UINT64;
    const CompiledOutput output{
        .name = "count.cmd",
        .point = 2,
        .kind = OutputKind::SETPOINT,
        .limits = OutputLimits{.min = std::nullopt,
                               .max = uint64_value(9007199254740992U)},
        .raw_width = 64,
        .fail_safe = test::HOLD_FAIL_SAFE};
    const std::uint64_t two_53 = 9007199254740992U;
    EXPECT_TRUE(check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_UINT64, two_53),
                              rig.target(output), rig.reads, NOW)
                    .order);
    EXPECT_EQ(
        check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_UINT64, two_53 + 1),
                      rig.target(output), rig.reads, NOW)
            .answer,
        rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4AValueOutsideTheRawTypeIsRefused) {
    // 4000.0 with gain 0.1 is 40000: outside int16 (8.4).
    Rig rig;
    rig.setpoint.limits = OutputLimits{};
    EXPECT_EQ(check_request(direct_float(4000.0), rig.target(rig.setpoint),
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::INVALID_VALUE));
}

// A DIRECT from AUTO (allowed on every output) of `value` to `output`.
CheckOutcome auto_direct(Rig& rig, const CompiledOutput& output,
                         std::uint8_t type, std::uint64_t value) {
    rig.reads.mode_reading = Reads::good_int(1);
    return check_request(with(SCADA_OP_DIRECT, type, value, SCADA_SOURCE_AUTO),
                         rig.target(output), rig.reads, NOW);
}

TEST(CommandCheck, Check4ADoubleTakesOneOrTwo) {
    Rig rig;
    EXPECT_TRUE(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 1).order);
    EXPECT_TRUE(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 2).order);
    EXPECT_EQ(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 0).answer,
              rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 3).answer,
              rejected(Reason::INVALID_VALUE));
}

// The raw value an AUTO request of `state` to the rig's single gives,
// and what its order sends.
struct SingleWrite {
    RawValue raw;
    OrderChoice choice;
};
SingleWrite single_write(Rig& rig, bool state) {
    const CheckOutcome outcome =
        auto_direct(rig, rig.single, SCADA_TYPE_BOOL, state ? 1 : 0);
    EXPECT_TRUE(outcome.order);
    return SingleWrite{.raw = outcome.value.raw,
                       .choice = order_choice(rig.single, outcome.requested,
                                              outcome.value.raw)};
}

// CS 4.7: `invert` applies on write. An operator's ON to an inverted
// point writes the device's 0 (the committee on the 8a-2c plan: the
// state was written without it).
TEST(CommandCheck, Check4ASingleIsWrittenWithTheTargetsInvert) {
    Rig rig;
    rig.device.points[1].rules.invert = true;
    const SingleWrite closed = single_write(rig, true);
    EXPECT_EQ(closed.choice.list, OrderList::VALUE);
    EXPECT_EQ(closed.choice.pattern, 0U);
    EXPECT_EQ(closed.choice.width, 1U);
    EXPECT_EQ(single_write(rig, false).choice.pattern, 1U);
    rig.device.points[1].rules.invert = false;
    EXPECT_EQ(single_write(rig, true).choice.pattern, 1U);
    EXPECT_EQ(single_write(rig, false).choice.pattern, 0U);
}

// A single on a register writes the register's raw width, not one bit.
TEST(CommandCheck, Check4ASingleOnARegisterIsWrittenInItsWidth) {
    Rig rig;
    rig.device.points[1].rules.raw_kind = RawKind::UNSIGNED;
    rig.single.raw_width = 16;
    const SingleWrite closed = single_write(rig, true);
    EXPECT_EQ(closed.raw.width, 16U);
    EXPECT_EQ(closed.choice.pattern, 1U);
    EXPECT_EQ(closed.choice.width, 16U);
}

TEST(CommandCheck, Check4OnOnlyRefusesOff) {
    Rig rig;
    EXPECT_TRUE(auto_direct(rig, rig.single, SCADA_TYPE_BOOL, 0).order);
    rig.single.on_only = true;
    EXPECT_EQ(auto_direct(rig, rig.single, SCADA_TYPE_BOOL, 0).answer,
              rejected(Reason::INVALID_VALUE));
    EXPECT_TRUE(auto_direct(rig, rig.single, SCADA_TYPE_BOOL, 1).order);
}

TEST(CommandCheck, Check4APulseAndATriggerTakeOneOnly) {
    Rig rig;
    for (const OutputKind kind : {OutputKind::PULSE, OutputKind::TRIGGER}) {
        rig.single.kind = kind;
        EXPECT_EQ(auto_direct(rig, rig.single, SCADA_TYPE_BOOL, 0).answer,
                  rejected(Reason::INVALID_VALUE));
        EXPECT_TRUE(auto_direct(rig, rig.single, SCADA_TYPE_BOOL, 1).order);
    }
}

TEST(CommandCheck, Check4AStepTakesPlusOrMinusOne) {
    Rig rig;
    CompiledOutput step = rig.breaker_cmd;
    step.kind = OutputKind::STEP;
    EXPECT_TRUE(auto_direct(rig, step, SCADA_TYPE_INT64, 1).order);
    EXPECT_TRUE(auto_direct(rig, step, SCADA_TYPE_INT64,
                            std::bit_cast<std::uint64_t>(std::int64_t{-1}))
                    .order);
    EXPECT_EQ(auto_direct(rig, step, SCADA_TYPE_INT64, 2).answer,
              rejected(Reason::INVALID_VALUE));
}

// --- Check 5: source against mode (D-92, O-2) --------------------------------

// The answer to a valid DIRECT from `source` with the mode tag at `mode`.
Answer from_in_mode(std::uint8_t source, std::int64_t mode) {
    Rig rig;
    rig.reads.mode_reading = Reads::good_int(mode);
    const CheckOutcome outcome = check_request(
        direct_float(1.0, source), rig.target(rig.setpoint), rig.reads, NOW);
    return outcome.order ? Answer{} : outcome.answer;
}

TEST(CommandCheck, Check5EachSourceNeedsItsMode) {
    const Answer order{};
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_OPERATOR, 2), order);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_REMOTE, 3), order);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_AUTO, 1), order);
}

TEST(CommandCheck, Check5AnotherModeIsNotAuthorised) {
    const Answer not_authorised{.status = SCADA_RESULT_NOT_AUTHORISED};
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_OPERATOR, 1), not_authorised);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_REMOTE, 2), not_authorised);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_AUTO, 3), not_authorised);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_AUTO, 0), not_authorised);
    EXPECT_EQ(from_in_mode(SCADA_SOURCE_AUTO, 4), not_authorised);
}

// The mode tag of a stopped `scada-cmd`: BAD with `flags` and a stored
// `mode`.
TagReading owner_down(std::int64_t mode, std::uint16_t flags) {
    TagReading reading = Reads::good_int(mode);
    reading.value.quality = SCADA_QUALITY_BAD;
    reading.value.quality_flags = flags;
    return reading;
}

TEST(CommandCheck, Check5AutoGoesOnWhileTheModesOwnerIsDown) {
    // Ruling O-2: BAD with OWNER_DOWN as its only flag and a stored AUTO.
    Rig rig;
    rig.reads.mode_reading = owner_down(1, SCADA_FLAG_OWNER_DOWN);
    EXPECT_TRUE(check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                              rig.target(rig.setpoint), rig.reads, NOW)
                    .order);
}

TEST(CommandCheck, Check5TheStoredModeServesOnlyAuto) {
    Rig rig;
    rig.reads.mode_reading = owner_down(2, SCADA_FLAG_OWNER_DOWN);
    EXPECT_EQ(check_request(direct_float(1.0), rig.target(rig.setpoint),
                            rig.reads, NOW)
                  .answer,
              (Answer{.status = SCADA_RESULT_NOT_AUTHORISED}));
    rig.reads.mode_reading =
        owner_down(1, SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_NOT_INIT);
    EXPECT_EQ(check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                            rig.target(rig.setpoint), rig.reads, NOW)
                  .answer,
              (Answer{.status = SCADA_RESULT_NOT_AUTHORISED}));
}

TEST(CommandCheck, Check5FailsClosed) {
    Rig rig;
    const auto auto_with = [&](TagReading mode) {
        rig.reads.mode_reading = mode;
        return check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                             rig.target(rig.setpoint), rig.reads, NOW)
            .answer;
    };
    const Answer not_authorised{.status = SCADA_RESULT_NOT_AUTHORISED};
    TagReading mode = Reads::good_int(1);
    mode.code = SCADA_E_NOT_FOUND;
    EXPECT_EQ(auto_with(mode), not_authorised);
    mode = Reads::good_int(1);
    mode.value.quality_flags = SCADA_FLAG_NOT_INIT;
    EXPECT_EQ(auto_with(mode), not_authorised);
    mode = Reads::good_int(1);
    mode.value.quality = SCADA_QUALITY_UNCERTAIN;
    EXPECT_EQ(auto_with(mode), not_authorised);
    mode = Reads::good_bool(true);  // not an INT64 tag
    EXPECT_EQ(auto_with(mode), not_authorised);
}

// --- Check 6: the local panel (R-16) ---------------------------------------

TEST(CommandCheck, Check6TheLocalPanelBlocksAutoAndFailsClosed) {
    Rig rig;
    rig.setpoint.local_blocks_auto = true;
    rig.reads.mode_reading = Reads::good_int(1);
    const auto auto_with = [&](TagReading panel) {
        rig.reads.panel_reading = panel;
        return check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                             rig.target(rig.setpoint), rig.reads, NOW);
    };
    const Answer local{.status = SCADA_RESULT_NOT_AUTHORISED,
                       .reason = Reason::LOCAL_AUTHORITY};
    EXPECT_TRUE(auto_with(Reads::good_bool(false)).order);
    EXPECT_EQ(auto_with(Reads::good_bool(true)).answer, local);
    TagReading bad = Reads::good_bool(false);
    bad.value.quality = SCADA_QUALITY_BAD;
    EXPECT_EQ(auto_with(bad).answer, local);
    TagReading missing = Reads::good_bool(false);
    missing.code = SCADA_E_NOT_FOUND;
    EXPECT_EQ(auto_with(missing).answer, local);
}

// --- #197: LOCAL_TIME says nothing of the value ----------------------------

// `reading` with the flags `flags` added.
TagReading flagged(TagReading reading, std::uint16_t flags) {
    reading.value.quality_flags |= flags;
    return reading;
}

// --- R-21: the worker's check 6 at an AUTO order's first byte -------------

TEST(CommandCheck, TheWorkersCheck6RefusesEveryPanelThatIsNotGoodAndRemote) {
    // auto_allowed_by, the rule the worker applies to the panel it reads
    // right before an AUTO order's first byte (8.2 check 11, D-233), fails
    // closed as check 6 does: only a GOOD BOOL read without flags, other
    // than `active`, lets the order go.
    CompiledOutput output;
    output.local_blocks_auto = true;
    output.panel_active = true;
    const TagReading remote = Reads::good_bool(false);
    EXPECT_TRUE(auto_allowed_by(output, remote));
    EXPECT_FALSE(auto_allowed_by(output, Reads::good_bool(true)));  // local
    TagReading bad = remote;
    bad.value.quality = SCADA_QUALITY_BAD;
    EXPECT_FALSE(auto_allowed_by(output, bad));
    TagReading uncertain = remote;
    uncertain.value.quality = SCADA_QUALITY_UNCERTAIN;
    EXPECT_FALSE(auto_allowed_by(output, uncertain));
    EXPECT_FALSE(auto_allowed_by(output, flagged(remote, SCADA_FLAG_STALE)));
    EXPECT_FALSE(
        auto_allowed_by(output, flagged(remote, SCADA_FLAG_OWNER_DOWN)));
    EXPECT_FALSE(auto_allowed_by(output, flagged(remote, SCADA_FLAG_NOT_INIT)));
    TagReading neither = remote;
    neither.value.value = 2;  // no BOOL: known as neither state
    EXPECT_FALSE(auto_allowed_by(output, neither));
    TagReading missing = remote;
    missing.code = SCADA_E_NOT_FOUND;  // no handle: TagWriter::panel
    EXPECT_FALSE(auto_allowed_by(output, missing));
    TagReading busy = remote;
    busy.code = SCADA_E_BUSY;  // the library could not read it
    EXPECT_FALSE(auto_allowed_by(output, busy));
    TagReading wrong_type = remote;
    wrong_type.value.type = SCADA_TYPE_INT64;
    EXPECT_FALSE(auto_allowed_by(output, wrong_type));
    EXPECT_FALSE(auto_allowed_by(output, TagReading{}));  // never read
    // An area that does not block AUTO is never refused, whatever the panel.
    output.local_blocks_auto = false;
    EXPECT_TRUE(auto_allowed_by(output, missing));
    // `active: false`: local reads false.
    output.local_blocks_auto = true;
    output.panel_active = false;
    EXPECT_FALSE(auto_allowed_by(output, remote));
    EXPECT_TRUE(auto_allowed_by(output, Reads::good_bool(true)));
    // Not remote only because it is not the value that reads local.
    EXPECT_FALSE(auto_allowed_by(output, neither));
}

// A request from `source` with the mode tag reading `mode` GOOD with
// `flags`, through the checks.
CheckOutcome with_mode(Rig& rig, std::uint8_t source, OutputMode mode,
                       std::uint16_t flags) {
    rig.reads.mode_reading =
        flagged(Reads::good_int(static_cast<std::int64_t>(mode)), flags);
    return check_request(direct_float(1.0, source), rig.target(rig.setpoint),
                         rig.reads, NOW);
}

TEST(CommandCheck, Check5IgnoresTheTimestampFlags) {
    // A mode tag its owner wrote without a device time carries LOCAL_TIME
    // (TD 6), and one whose clock may be wrong TIME_UNCERTAIN: both describe
    // the timestamp, not the value, and pass (ruling c59, D-362).
    Rig rig;
    EXPECT_TRUE(with_mode(rig, SCADA_SOURCE_OPERATOR, OutputMode::MANUAL,
                          SCADA_FLAG_LOCAL_TIME)
                    .order);
    EXPECT_TRUE(with_mode(rig, SCADA_SOURCE_OPERATOR, OutputMode::MANUAL,
                          SCADA_FLAG_TIME_UNCERTAIN)
                    .order);
    EXPECT_TRUE(with_mode(rig, SCADA_SOURCE_OPERATOR, OutputMode::MANUAL,
                          SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_TIME_UNCERTAIN)
                    .order);
    EXPECT_TRUE(with_mode(rig, SCADA_SOURCE_REMOTE, OutputMode::REMOTE,
                          SCADA_FLAG_TIME_UNCERTAIN)
                    .order);
    EXPECT_TRUE(with_mode(rig, SCADA_SOURCE_AUTO, OutputMode::AUTO,
                          SCADA_FLAG_TIME_UNCERTAIN)
                    .order);
}

TEST(CommandCheck, Check5StillRefusesTheFlagsOfTheValue) {
    // Every flag of the value fails, alone or beside the timestamp flags.
    Rig rig;
    const Answer refused{.status = SCADA_RESULT_NOT_AUTHORISED};
    for (const std::uint16_t flags :
         {std::uint16_t{SCADA_FLAG_STALE}, std::uint16_t{SCADA_FLAG_NOT_INIT},
          std::uint16_t{SCADA_FLAG_RESTORED},
          std::uint16_t{SCADA_FLAG_TIME_UNCERTAIN | SCADA_FLAG_STALE},
          std::uint16_t{SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_STALE}}) {
        EXPECT_EQ(
            with_mode(rig, SCADA_SOURCE_OPERATOR, OutputMode::MANUAL, flags)
                .answer,
            refused)
            << flags;
    }
}

TEST(CommandCheck, Check5OwnerDownKeepsAutoWithTheTimestampFlags) {
    // O-2: the stored record of scada-cmd's mode carries LOCAL_TIME, and a
    // read while it is down adds OWNER_DOWN; TIME_UNCERTAIN is no flag of
    // the value either (ruling c59, D-362).
    Rig rig;
    TagReading down = Reads::good_int(1);
    down.value.quality = SCADA_QUALITY_BAD;
    const auto auto_with = [&](std::uint16_t flags) {
        rig.reads.mode_reading = flagged(down, flags);
        return check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                             rig.target(rig.setpoint), rig.reads, NOW);
    };
    EXPECT_TRUE(auto_with(SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_LOCAL_TIME).order);
    EXPECT_TRUE(
        auto_with(SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_TIME_UNCERTAIN).order);
    EXPECT_TRUE(auto_with(SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_LOCAL_TIME |
                          SCADA_FLAG_TIME_UNCERTAIN)
                    .order);
    EXPECT_FALSE(auto_with(SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_STALE).order);
    EXPECT_FALSE(auto_with(SCADA_FLAG_TIME_UNCERTAIN).order);  // BAD alone
}

TEST(CommandCheck, TheFailSafesAutoReadIsCheck5s) {
    // The fail-safe asks whether the mode reads AUTO while scada-cmd is
    // down (mode_reads_auto, check 5's AUTO predicate).
    TagReading down = Reads::good_int(1);
    down.value.quality = SCADA_QUALITY_BAD;
    EXPECT_TRUE(mode_reads_auto(
        flagged(down, SCADA_FLAG_OWNER_DOWN | SCADA_FLAG_TIME_UNCERTAIN)));
    EXPECT_TRUE(mode_reads_auto(
        flagged(Reads::good_int(1), SCADA_FLAG_TIME_UNCERTAIN)));
    EXPECT_FALSE(
        mode_reads_auto(flagged(Reads::good_int(1), SCADA_FLAG_STALE)));
}

// An AUTO request to a `local_blocks_auto` output whose panel input reads
// `panel` GOOD with `flags`, through the checks.
CheckOutcome auto_with_panel(Rig& rig, bool panel, std::uint16_t flags) {
    rig.setpoint.local_blocks_auto = true;
    rig.reads.mode_reading = Reads::good_int(1);
    rig.reads.panel_reading = flagged(Reads::good_bool(panel), flags);
    return check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                         rig.target(rig.setpoint), rig.reads, NOW);
}

TEST(CommandCheck, Check6IgnoresTheTimestampFlags) {
    Rig rig;
    EXPECT_TRUE(auto_with_panel(rig, false, SCADA_FLAG_LOCAL_TIME).order);
    EXPECT_TRUE(auto_with_panel(rig, false, SCADA_FLAG_TIME_UNCERTAIN).order);
    EXPECT_TRUE(
        auto_with_panel(rig, false,
                        SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_TIME_UNCERTAIN)
            .order);
}

TEST(CommandCheck, Check6StillRefusesLocalAndTheFlagsOfTheValue) {
    Rig rig;
    const Answer local{.status = SCADA_RESULT_NOT_AUTHORISED,
                       .reason = Reason::LOCAL_AUTHORITY};
    // In local, with the timestamp flags: still local.
    EXPECT_EQ(auto_with_panel(rig, true, SCADA_FLAG_TIME_UNCERTAIN).answer,
              local);
    for (const std::uint16_t flags :
         {std::uint16_t{SCADA_FLAG_STALE}, std::uint16_t{SCADA_FLAG_COMM_FAIL},
          std::uint16_t{SCADA_FLAG_TIME_UNCERTAIN | SCADA_FLAG_COMM_FAIL}}) {
        EXPECT_EQ(auto_with_panel(rig, false, flags).answer, local) << flags;
    }
}

TEST(CommandCheck, R21sPanelCheckIsCheck6s) {
    // auto_allowed is check 6's predicate where R-20 and R-21 run it.
    CompiledOutput output;
    output.local_blocks_auto = true;
    EXPECT_TRUE(auto_allowed_by(
        output, flagged(Reads::good_bool(false), SCADA_FLAG_TIME_UNCERTAIN)));
    EXPECT_FALSE(auto_allowed_by(
        output, flagged(Reads::good_bool(true), SCADA_FLAG_TIME_UNCERTAIN)));
}

TEST(CommandCheck, TheMasksDropTheTimestampFlags) {
    // Checks 5 and 6: LOCAL_TIME and TIME_UNCERTAIN.
    EXPECT_EQ(authority_flags(SCADA_FLAG_LOCAL_TIME), 0U);
    EXPECT_EQ(authority_flags(SCADA_FLAG_TIME_UNCERTAIN), 0U);
    EXPECT_EQ(authority_flags(SCADA_FLAG_TIME_UNCERTAIN | SCADA_FLAG_STALE),
              SCADA_FLAG_STALE);
    EXPECT_EQ(authority_flags(0xFFFFU),
              0xFFFFU & ~static_cast<unsigned>(SCADA_FLAG_LOCAL_TIME |
                                               SCADA_FLAG_TIME_UNCERTAIN));
    // The rate's reference: LOCAL_TIME alone.
    EXPECT_EQ(reference_flags(SCADA_FLAG_LOCAL_TIME), 0U);
    EXPECT_EQ(reference_flags(SCADA_FLAG_TIME_UNCERTAIN),
              SCADA_FLAG_TIME_UNCERTAIN);
    EXPECT_EQ(reference_flags(0xFFFFU),
              0xFFFFU & ~static_cast<unsigned>(SCADA_FLAG_LOCAL_TIME));
}

TEST(CommandCheck, Check6TheOperatorIsNotBlockedByThePanel) {
    Rig rig;
    rig.setpoint.local_blocks_auto = true;
    rig.reads.panel_reading = Reads::good_bool(true);
    EXPECT_TRUE(check_request(direct_float(1.0), rig.target(rig.setpoint),
                              rig.reads, NOW)
                    .order);
    EXPECT_EQ(rig.reads.panel_reads, 0);
}

// --- Check 7: selections, none live until slice 7 ---------------------------

TEST(CommandCheck, Check7WithNoSelectionLive) {
    // A SELECT makes the selection, with no device I/O (8.6, gateway
    // select); an OPERATE names none; a CANCEL has nothing to cancel.
    Rig rig;
    const CheckOutcome selected =
        check_request(with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2),
                      rig.target(rig.breaker_cmd), rig.reads, NOW);
    EXPECT_FALSE(selected.order);
    EXPECT_TRUE(selected.select);
    EXPECT_EQ(selected.answer, Answer{});
    const auto on_breaker = [&](std::uint8_t operation, std::uint8_t type,
                                std::uint64_t value) {
        return check_request(with(operation, type, value),
                             rig.target(rig.breaker_cmd), rig.reads, NOW);
    };
    EXPECT_EQ(on_breaker(SCADA_OP_OPERATE, SCADA_TYPE_INT64, 2).answer,
              rejected(Reason::NOT_SELECTED));
    const CheckOutcome cancelled = on_breaker(SCADA_OP_CANCEL, 0, 0);
    EXPECT_EQ(cancelled.answer, (Answer{.status = SCADA_RESULT_OK,
                                        .reason = Reason::NOTHING_TO_CANCEL}));
    EXPECT_FALSE(cancelled.ends_selection);
}

// The breaker's selection: request 5, the operator 1, value 2 (closed).
Selection held_breaker() {
    return Selection{.used = true,
                     .request_id = 5,
                     .source = SCADA_SOURCE_OPERATOR,
                     .user_id = 1,
                     .value_type = SCADA_TYPE_INT64,
                     .value = 2,
                     .made_ns = NOW,
                     .until_ns = NOW + (30 * SECOND)};
}

// An OPERATE (or CANCEL) of the breaker's selection 5.
scada_write_request naming(std::uint8_t operation, std::uint64_t value = 2) {
    scada_write_request request =
        with(operation, operation == SCADA_OP_CANCEL ? 0 : SCADA_TYPE_INT64,
             operation == SCADA_OP_CANCEL ? 0 : value);
    request.select_request_id = 5;
    return request;
}

// R-22 (DI 8.13, interim): an output whose `on_shutdown` or
// `on_generation_change` is not `hold`, or that has a `refresh`, refuses
// DIRECT, SELECT and OPERATE at check 3 with REJECTED NOT_SUPPORTED;
// `on_control_loss` alone does not. An output whose fail-safe data is not
// compiled refuses them too (fail closed).
// A DIRECT on the setpoint, a SELECT and an OPERATE of a live selection on
// the breaker, both with `fail_safe`.
struct R22Outcomes {
    CheckOutcome direct;
    CheckOutcome select;
    CheckOutcome operate;
};

// `held`: the protocol's reason (CompiledOutput::held; DI 0.15, D-258).
// `local`: a local output's (CompiledOutput::local; D-274).
R22Outcomes r22_outcomes(const OutputFailSafe& fail_safe, HeldReason held = {},
                         bool local = false) {
    Rig rig;
    rig.breaker_cmd.fail_safe = fail_safe;
    rig.setpoint.fail_safe = fail_safe;
    rig.breaker_cmd.held = held;
    rig.setpoint.held = held;
    rig.breaker_cmd.local = local;
    rig.setpoint.local = local;
    R22Outcomes outcomes{
        .direct = check_request(direct_float(1.0), rig.target(rig.setpoint),
                                rig.reads, NOW),
        .select = check_request(with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2),
                                rig.target(rig.breaker_cmd), rig.reads, NOW),
        .operate = {}};
    CheckTarget selected = rig.target(rig.breaker_cmd);
    selected.selection = held_breaker();
    outcomes.operate =
        check_request(naming(SCADA_OP_OPERATE), selected, rig.reads, NOW);
    return outcomes;
}

OutputFailSafe holding_but(void (*change)(OutputFailSafe&)) {
    OutputFailSafe made = test::HOLD_FAIL_SAFE;
    change(made);
    return made;
}

// REJECTED NOT_SUPPORTED, with no order and no selection.
bool refused_by_r22(const CheckOutcome& outcome) {
    return outcome.answer == rejected(Reason::NOT_SUPPORTED) &&
           !outcome.order && !outcome.select;
}

// DIRECT, SELECT and OPERATE all refused by R-22.
void expect_all_refused(const R22Outcomes& outcomes) {
    EXPECT_TRUE(refused_by_r22(outcomes.direct));
    EXPECT_TRUE(refused_by_r22(outcomes.select));
    EXPECT_TRUE(refused_by_r22(outcomes.operate));
}

TEST(CommandCheck, Check3R22RefusesWritesAndSelectionsOnOutputsItHolds) {
    for (const OutputFailSafe& held : {
             holding_but([](OutputFailSafe& data) {
                 data.on_shutdown = FailSafeAction::SAFE;
             }),
             holding_but([](OutputFailSafe& data) {
                 data.on_shutdown = FailSafeAction::RELEASE;
             }),
             holding_but([](OutputFailSafe& data) {
                 data.on_generation_change = FailSafeAction::SAFE;
             }),
             holding_but(
                 [](OutputFailSafe& data) { data.refresh_ns = SECOND; }),
             OutputFailSafe{},  // not compiled
         }) {
        const R22Outcomes outcomes = r22_outcomes(held);
        EXPECT_TRUE(refused_by_r22(outcomes.direct));
        EXPECT_TRUE(refused_by_r22(outcomes.select));
        EXPECT_TRUE(refused_by_r22(outcomes.operate));
    }
}

// `on_control_loss` alone, and an output that holds in every case, take
// commands.
TEST(CommandCheck, Check3R22LeavesOutputsThatHoldOnStopAndGeneration) {
    for (const OutputFailSafe& taking : {
             holding_but([](OutputFailSafe& data) {
                 data.on_control_loss = FailSafeAction::SAFE;
             }),
             test::HOLD_FAIL_SAFE,
         }) {
        const R22Outcomes outcomes = r22_outcomes(taking);
        EXPECT_TRUE(outcomes.direct.order);
        EXPECT_TRUE(outcomes.select.select);
        EXPECT_TRUE(outcomes.operate.order);
    }
}

// A local output's on_shutdown, on_control_loss and on_generation_change
// are carried out by the scan engine and the stop (D-272, D-254), so R-22
// no longer refuses its commands for them (the SCADA review of the 287-d
// plan, D; D-274).
TEST(CommandCheck, Check3R22TakesCommandsOnALocalOutputWhoseActionsAreCarried) {
    OutputFailSafe all = test::HOLD_FAIL_SAFE;
    all.on_shutdown = FailSafeAction::SAFE;
    all.on_control_loss = FailSafeAction::RELEASE;
    all.on_generation_change = FailSafeAction::SAFE;
    for (const OutputFailSafe& taking : {
             all,
             holding_but([](OutputFailSafe& data) {
                 data.on_shutdown = FailSafeAction::RELEASE;
             }),
             holding_but([](OutputFailSafe& data) {
                 data.on_generation_change = FailSafeAction::SAFE;
             }),
             test::HOLD_FAIL_SAFE,
         }) {
        const R22Outcomes outcomes = r22_outcomes(taking, {}, true);
        EXPECT_TRUE(outcomes.direct.order);
        EXPECT_TRUE(outcomes.select.select);
        EXPECT_TRUE(outcomes.operate.order);
    }
}

// Still refused on a local output: a `refresh` (8.12 is not carried out),
// any action not compiled (fail closed), and an output its backend holds
// (W1). The same actions on a remote output stay refused (the first test).
TEST(CommandCheck, Check3R22StillRefusesALocalOutputWithRefreshOrNoData) {
    for (const OutputFailSafe& held : {
             holding_but(
                 [](OutputFailSafe& data) { data.refresh_ns = SECOND; }),
             holding_but([](OutputFailSafe& data) {
                 data.on_shutdown = FailSafeAction::NOT_COMPILED;
             }),
             holding_but([](OutputFailSafe& data) {
                 data.on_control_loss = FailSafeAction::NOT_COMPILED;
             }),
             holding_but([](OutputFailSafe& data) {
                 data.on_generation_change = FailSafeAction::NOT_COMPILED;
             }),
             OutputFailSafe{},  // not compiled
         }) {
        expect_all_refused(r22_outcomes(held, {}, true));
    }
    expect_all_refused(r22_outcomes(
        test::HOLD_FAIL_SAFE, HeldReason("the backend cannot write it"), true));
}

// R-22 leaves CANCEL to its own rules (with no selection possible, OK
// NOTHING_TO_CANCEL) and READ_NOW unaffected.
TEST(CommandCheck, Check3R22LeavesCancelAndReadNow) {
    Rig rig;
    rig.breaker_cmd.fail_safe.on_shutdown = FailSafeAction::SAFE;
    rig.setpoint.fail_safe.on_shutdown = FailSafeAction::SAFE;
    EXPECT_EQ(check_request(with(SCADA_OP_CANCEL, 0, 0),
                            rig.target(rig.breaker_cmd), rig.reads, NOW)
                  .answer,
              (Answer{.status = SCADA_RESULT_OK,
                      .reason = Reason::NOTHING_TO_CANCEL}));
    CheckTarget level = rig.target(rig.setpoint);
    level.point = &rig.device.points[3];
    level.read_now = read_now_request(rig.device.plan, 3);
    EXPECT_TRUE(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .order);
}

// An output its protocol cannot write yet (CompiledOutput::held; DI 8.2
// check 3, 0.15; D-258) refuses DIRECT, SELECT and OPERATE with REJECTED
// NOT_SUPPORTED, with no order and no selection, though it holds in every
// case: check 3 tests only whether the reason is empty.
TEST(CommandCheck, Check3RefusesWritesAndSelectionsOnAnOutputItsProtocolHolds) {
    const R22Outcomes outcomes =
        r22_outcomes(test::HOLD_FAIL_SAFE, "writes are not in this build");
    EXPECT_TRUE(refused_by_r22(outcomes.direct));
    EXPECT_TRUE(refused_by_r22(outcomes.select));
    EXPECT_TRUE(refused_by_r22(outcomes.operate));
    // A reason of one character holds as well as a sentence.
    const R22Outcomes short_reason = r22_outcomes(test::HOLD_FAIL_SAFE, "x");
    EXPECT_TRUE(refused_by_r22(short_reason.direct));
    EXPECT_TRUE(refused_by_r22(short_reason.select));
    EXPECT_TRUE(refused_by_r22(short_reason.operate));
}

// The protocol's hold leaves CANCEL to its own rules (with no selection
// possible, OK NOTHING_TO_CANCEL) and READ_NOW allowed.
TEST(CommandCheck, Check3AnOutputItsProtocolHoldsLeavesCancelAndReadNow) {
    Rig rig;
    rig.breaker_cmd.held = "writes are not in this build";
    rig.setpoint.held = "writes are not in this build";
    EXPECT_EQ(check_request(with(SCADA_OP_CANCEL, 0, 0),
                            rig.target(rig.breaker_cmd), rig.reads, NOW)
                  .answer,
              (Answer{.status = SCADA_RESULT_OK,
                      .reason = Reason::NOTHING_TO_CANCEL}));
    CheckTarget level = rig.target(rig.setpoint);
    level.point = &rig.device.points[3];
    level.read_now = read_now_request(rig.device.plan, 3);
    EXPECT_TRUE(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .order);
}

TEST(CommandCheck, Check7AnOperateThatNamesTheSelectionIsAnOrderAndEndsIt) {
    Rig rig;
    CheckTarget target = rig.target(rig.breaker_cmd);
    target.selection = held_breaker();
    const CheckOutcome operated =
        check_request(naming(SCADA_OP_OPERATE), target, rig.reads, NOW);
    EXPECT_TRUE(operated.order);
    EXPECT_TRUE(operated.ends_selection);
    const CheckOutcome cancelled =
        check_request(naming(SCADA_OP_CANCEL), target, rig.reads, NOW);
    EXPECT_EQ(cancelled.answer, Answer{});
    EXPECT_FALSE(cancelled.order);
    EXPECT_TRUE(cancelled.ends_selection);
}

TEST(CommandCheck, Check7AnOperateRefusedEarlierStillEndsItsSelection) {
    // Q2: rule 3 literally, a refusal at checks 3 to 6 included: here the
    // mode is no longer MANUAL (check 5).
    Rig rig;
    CheckTarget target = rig.target(rig.breaker_cmd);
    target.selection = held_breaker();
    rig.reads.mode_reading =
        Reads::good_int(static_cast<std::int64_t>(OutputMode::AUTO));
    const CheckOutcome operated =
        check_request(naming(SCADA_OP_OPERATE), target, rig.reads, NOW);
    EXPECT_EQ(operated.answer.status, SCADA_RESULT_NOT_AUTHORISED);
    EXPECT_TRUE(operated.ends_selection);
    // A value out of the double's range (check 4).
    const CheckOutcome invalid =
        check_request(naming(SCADA_OP_OPERATE, 7), target, rig.reads, NOW);
    EXPECT_FALSE(invalid.ends_selection);  // 7 is not the selection's value
    EXPECT_EQ(invalid.answer, rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check7AMismatchLeavesTheSelectionLive) {
    // Q3: another value, user or source is SELECTION_MISMATCH; another
    // request id is NOT_SELECTED; neither ends the selection.
    Rig rig;
    CheckTarget target = rig.target(rig.breaker_cmd);
    target.selection = held_breaker();
    scada_write_request other_value = naming(SCADA_OP_OPERATE, 1);
    scada_write_request other_user = naming(SCADA_OP_OPERATE);
    other_user.user_id = 2;
    scada_write_request other_id = naming(SCADA_OP_OPERATE);
    other_id.select_request_id = 6;
    scada_write_request cancel_other_user = naming(SCADA_OP_CANCEL);
    cancel_other_user.user_id = 2;
    for (const auto& [request, reason] :
         std::vector<std::pair<scada_write_request, Reason>>{
             {other_value, Reason::SELECTION_MISMATCH},
             {other_user, Reason::SELECTION_MISMATCH},
             {other_id, Reason::NOT_SELECTED},
             {cancel_other_user, Reason::SELECTION_MISMATCH}}) {
        const CheckOutcome outcome =
            check_request(request, target, rig.reads, NOW);
        EXPECT_EQ(outcome.answer, rejected(reason));
        EXPECT_FALSE(outcome.ends_selection);
        EXPECT_FALSE(outcome.order);
    }
}

TEST(CommandCheck, Check7ALiveSelectionRefusesASelectAndADirect) {
    // Rules 1 and 4, whoever sends them.
    Rig rig;
    CheckTarget target = rig.target(rig.breaker_cmd);
    target.selection = held_breaker();
    EXPECT_EQ(check_request(with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2), target,
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::ALREADY_SELECTED));
    rig.reads.mode_reading =
        Reads::good_int(static_cast<std::int64_t>(OutputMode::AUTO));
    EXPECT_EQ(check_request(
                  with(SCADA_OP_DIRECT, SCADA_TYPE_INT64, 2, SCADA_SOURCE_AUTO),
                  target, rig.reads, NOW)
                  .answer,
              rejected(Reason::SELECTED));
}

TEST(CommandCheck, Check7ASelectWhileAWriteOfTheOutputIsPendingIsBusy) {
    // B2: not while a write order of the output is queued or in flight.
    Rig rig;
    CheckTarget target = rig.target(rig.breaker_cmd);
    target.writes_pending = true;
    const CheckOutcome outcome = check_request(
        with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2), target, rig.reads, NOW);
    EXPECT_EQ(outcome.answer, rejected(Reason::BUSY));
    EXPECT_FALSE(outcome.select);
}

TEST(CommandCheck, Check9ASelectLooksAtTheLimitsAndReservesNothing) {
    // Q1: the SELECT is refused RATE_LIMITED when the limits would refuse a
    // write now, and holds no place: its OPERATE reserves.
    Rig rig;
    rig.limiter = WriteLimiter(WriteLimits{.min_interval_ns = SECOND});
    count_write(rig.limiter, NOW);
    const scada_write_request select =
        with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2);
    EXPECT_EQ(check_request(select, rig.target(rig.breaker_cmd), rig.reads,
                            NOW + SECOND - 1)
                  .answer,
              rejected(Reason::RATE_LIMITED));
    EXPECT_TRUE(check_request(select, rig.target(rig.breaker_cmd), rig.reads,
                              NOW + SECOND)
                    .select);
    // Nothing reserved: a reservation now still passes.
    EXPECT_TRUE(rig.limiter.reserve(NOW + SECOND, LATER));
}

TEST(CommandCheck, Check8ASelectOnADeviceNotConnectedIsCommFail) {
    // The review of PR 229: a SELECT needs a RUNNING device; a DIRECT on
    // a CONNECTING one still passes, answered by the worker at check 11.
    Rig rig;
    const CheckOutcome selected = check_request(
        with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2),
        rig.target(rig.breaker_cmd, DeviceStatus::CONNECTING), rig.reads, NOW);
    EXPECT_EQ(selected.answer, rejected(Reason::COMM_FAIL));
    EXPECT_FALSE(selected.select);
    EXPECT_TRUE(
        check_request(direct_float(1.0),
                      rig.target(rig.setpoint, DeviceStatus::CONNECTING),
                      rig.reads, NOW)
            .order);
}

TEST(CommandCheck, Check8ASelectOnAnUnavailableDeviceIsRefused) {
    Rig rig;
    EXPECT_EQ(check_request(with(SCADA_OP_SELECT, SCADA_TYPE_INT64, 2),
                            rig.target(rig.breaker_cmd, DeviceStatus::DEMOTED),
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::DEVICE_UNAVAILABLE));
}

// --- Check 8: the device's state --------------------------------------------

// The answer to a valid DIRECT on a device in `state`.
CheckOutcome in_state(DeviceStatus state) {
    Rig rig;
    return check_request(direct_float(1.0), rig.target(rig.setpoint, state),
                         rig.reads, NOW);
}

TEST(CommandCheck, Check8ADisabledOrMismatchedDeviceIsAConfigMismatch) {
    EXPECT_EQ(in_state(DeviceStatus::DISABLED).answer,
              rejected(Reason::CONFIG_MISMATCH));
    EXPECT_EQ(in_state(DeviceStatus::MISMATCH).answer,
              rejected(Reason::CONFIG_MISMATCH));
}

TEST(CommandCheck, Check8ADemotedRefusingOrInitialisingDeviceIsUnavailable) {
    EXPECT_EQ(in_state(DeviceStatus::DEMOTED).answer,
              rejected(Reason::DEVICE_UNAVAILABLE));
    EXPECT_EQ(in_state(DeviceStatus::REFUSING).answer,
              rejected(Reason::DEVICE_UNAVAILABLE));
    // The strict interim of D-147: no write while INITIALISING.
    EXPECT_EQ(in_state(DeviceStatus::INITIALISING).answer,
              rejected(Reason::DEVICE_UNAVAILABLE));
}

TEST(CommandCheck, Check8ARunningOrConnectingDevicePasses) {
    // CONNECTING is the worker's check 11.
    EXPECT_TRUE(in_state(DeviceStatus::CONNECTING).order);
    EXPECT_TRUE(in_state(DeviceStatus::RUNNING).order);
}

TEST(CommandCheck, Check8AReadNowOnADemotedDeviceIsAProbe) {
    Rig rig;
    CheckTarget level = rig.target(rig.setpoint, DeviceStatus::DEMOTED);
    level.output = nullptr;
    level.point = &rig.device.points[3];
    EXPECT_TRUE(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .order);
    level.state = DeviceStatus::MISMATCH;
    EXPECT_EQ(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .answer,
        rejected(Reason::CONFIG_MISMATCH));
}

TEST(CommandCheck, Check8AReadNowOnARefusingDeviceIsAProbe) {
    // The owner's ruling on #364 (DI 0.19, D-278): READ_NOW may probe a
    // refusing device at once; a write to it is still unavailable, and
    // READ_NOW on an initialising one too.
    Rig rig;
    CheckTarget level = rig.target(rig.setpoint, DeviceStatus::REFUSING);
    level.output = nullptr;
    level.point = &rig.device.points[3];
    EXPECT_TRUE(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .order);
    level.state = DeviceStatus::INITIALISING;
    EXPECT_EQ(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), level, rig.reads, NOW)
            .answer,
        rejected(Reason::DEVICE_UNAVAILABLE));
}

// --- Check 9: write limits (8.9) --------------------------------------------

TEST(CommandCheck, Check9AWriteBeyondItsLimitsIsRateLimited) {
    Rig rig;
    rig.limiter = WriteLimiter(WriteLimits{.min_interval_ns = SECOND});
    count_write(rig.limiter, NOW);
    EXPECT_EQ(check_request(direct_float(1.0), rig.target(rig.setpoint),
                            rig.reads, NOW + SECOND - 1)
                  .answer,
              rejected(Reason::RATE_LIMITED));
    EXPECT_TRUE(check_request(direct_float(1.0), rig.target(rig.setpoint),
                              rig.reads, NOW + SECOND)
                    .order);
}

TEST(WriteLimiter, NoLimitAllowsEveryWrite) {
    WriteLimiter limiter(WriteLimits{});
    count_write(limiter, NOW);
    EXPECT_TRUE(limiter.allows(NOW));
}

TEST(WriteLimiter, TheMinimumIntervalCountsFromTheLastWrite) {
    WriteLimiter limiter(WriteLimits{.min_interval_ns = SECOND});
    EXPECT_TRUE(limiter.allows(NOW));  // nothing counted yet
    count_write(limiter, NOW);
    EXPECT_FALSE(limiter.allows(NOW + SECOND - 1));
    EXPECT_TRUE(limiter.allows(NOW + SECOND));
}

TEST(WriteLimiter, AtMostMaxPerDayInAnyDay) {
    WriteLimiter limiter(WriteLimits{.max_per_day = 3});
    count_write(limiter, NOW);
    count_write(limiter, NOW + SECOND);
    EXPECT_TRUE(limiter.allows(NOW + 2 * SECOND));
    count_write(limiter, NOW + 2 * SECOND);
    EXPECT_FALSE(limiter.allows(NOW + 3 * SECOND));
    // A day after the oldest of the three, one more is allowed, not two.
    EXPECT_FALSE(limiter.allows(NOW + DAY - 1));
    EXPECT_TRUE(limiter.allows(NOW + DAY));
    count_write(limiter, NOW + DAY);
    EXPECT_FALSE(limiter.allows(NOW + DAY + SECOND - 1));
    EXPECT_TRUE(limiter.allows(NOW + DAY + SECOND));
}

TEST(WriteLimiter, LongAfterTheWholeDayIsFreeAgain) {
    WriteLimiter limiter(WriteLimits{.max_per_day = 3});
    count_write(limiter, NOW);
    count_write(limiter, NOW + 1);
    for (int write = 0; write < 3; ++write) {
        count_write(limiter, NOW + (3 * DAY) + write);
    }
    EXPECT_FALSE(limiter.allows(NOW + (3 * DAY) + 3));
}

TEST(WriteLimiter, AReservationHoldsItsPlaceUntilReleasedOrSent) {
    // S1: queued orders never pass the limits together.
    WriteLimiter day(WriteLimits{.max_per_day = 2});
    EXPECT_TRUE(day.reserve(NOW, LATER));
    EXPECT_TRUE(day.reserve(NOW, LATER + 1));
    EXPECT_FALSE(day.reserve(NOW, LATER + 2));  // two queued fill the day
    day.release(LATER);                         // nothing of one was sent
    EXPECT_TRUE(day.allows(NOW));
    day.commit(NOW + 1, LATER + 1);  // the other's first byte
    EXPECT_TRUE(day.reserve(NOW + 2, LATER));
    day.commit(NOW + 2, LATER);
    EXPECT_FALSE(day.allows(NOW + 3));
    EXPECT_TRUE(day.allows(NOW + 1 + DAY));

    WriteLimiter interval(WriteLimits{.min_interval_ns = SECOND});
    EXPECT_TRUE(interval.reserve(NOW, LATER));
    EXPECT_FALSE(interval.allows(NOW + (10 * SECOND)));  // one is queued
    interval.release(LATER);
    EXPECT_TRUE(interval.allows(NOW));  // nothing was sent
    EXPECT_TRUE(interval.reserve(NOW, LATER));
    interval.commit(NOW + SECOND, LATER);  // counted when sent
    EXPECT_FALSE(interval.allows(NOW + (2 * SECOND) - 1));
    EXPECT_TRUE(interval.allows(NOW + (2 * SECOND)));
}

TEST(WriteLimiter, AReleaseWithNoReservationChangesNothing) {
    WriteLimiter limiter(WriteLimits{.max_per_day = 1});
    limiter.release(LATER);
    EXPECT_TRUE(limiter.allows(NOW));
    EXPECT_TRUE(limiter.reserve(NOW, LATER));
    limiter.release(LATER);
    limiter.release(LATER);  // one reservation, given back once
    EXPECT_TRUE(limiter.reserve(NOW, LATER));
    EXPECT_FALSE(limiter.reserve(NOW, LATER));
}

TEST(WriteLimiter, AReleaseEndsItsOwnRequestsReservation) {
    // Released by its expiry: the other reservation stays, and still ends
    // at its own.
    WriteLimiter limiter(WriteLimits{.max_per_day = 2});
    EXPECT_TRUE(limiter.reserve(NOW, NOW + SECOND));
    EXPECT_TRUE(limiter.reserve(NOW, LATER));
    limiter.release(LATER);
    EXPECT_TRUE(limiter.reserve(NOW + SECOND, LATER));
    EXPECT_TRUE(limiter.reserve(NOW + SECOND, LATER + 1));
}

TEST(WriteLimiter, ASentWriteIsCountedReservedOrNot) {
    // F2: a reservation released by mistake and then committed still
    // counts the write, so `max_per_day: 1` lets no second one through.
    WriteLimiter limiter(WriteLimits{.max_per_day = 1});
    EXPECT_TRUE(limiter.reserve(NOW, LATER));
    limiter.release(LATER);
    limiter.commit(NOW, LATER);
    EXPECT_FALSE(limiter.reserve(NOW + 1, LATER));
    // A commit with no reservation at all counts too, for the interval.
    WriteLimiter interval(WriteLimits{.min_interval_ns = SECOND});
    interval.commit(NOW, LATER);
    EXPECT_FALSE(interval.allows(NOW + SECOND - 1));
    EXPECT_TRUE(interval.allows(NOW + SECOND));
}

TEST(WriteLimiter, AReservationEndsAtItsRequestsExpiry) {
    // F1: a reservation whose outcome never came refuses no write after
    // its request expired (nothing may be sent after expiry, DI 8.7).
    WriteLimiter day(WriteLimits{.max_per_day = 1});
    EXPECT_TRUE(day.reserve(NOW, NOW + SECOND));
    EXPECT_FALSE(day.allows(NOW + SECOND - 1));
    EXPECT_FALSE(day.reserve(NOW + SECOND - 1, LATER));
    EXPECT_TRUE(day.allows(NOW + SECOND));
    EXPECT_TRUE(day.reserve(NOW + SECOND, LATER));
    EXPECT_FALSE(day.reserve(NOW + SECOND, LATER));  // the new one holds

    WriteLimiter interval(WriteLimits{.min_interval_ns = SECOND});
    EXPECT_TRUE(interval.reserve(NOW, NOW + 5));
    EXPECT_FALSE(interval.allows(NOW + 4));
    EXPECT_TRUE(interval.reserve(NOW + 5, LATER));
}

TEST(WriteLimiter, AWriteSentBeforeAnEarlierOneCountsAtTheLater) {
    // Two reservations sent out of order: the times stay in order, so the
    // window still sees both writes.
    WriteLimiter limiter(WriteLimits{.max_per_day = 3});
    EXPECT_TRUE(limiter.reserve(NOW, LATER));
    EXPECT_TRUE(limiter.reserve(NOW, LATER + 1));
    limiter.commit(NOW + 10, LATER);
    limiter.commit(NOW + 5, LATER + 1);
    EXPECT_TRUE(limiter.reserve(NOW + DAY + 7, LATER));
    EXPECT_FALSE(limiter.reserve(NOW + DAY + 7, LATER));
}

TEST(WriteLimiter, LimitsAboveTheCapRefuseEveryWrite) {
    // S2: a max_per_day above MAX_WRITES_PER_DAY is never allocated. No
    // validated tree reaches this (CS 4.7; D-363): the path is defence in
    // depth, tested here directly at 100,001.
    const WriteLimiter at_cap(WriteLimits{.max_per_day = MAX_WRITES_PER_DAY});
    EXPECT_TRUE(at_cap.allows(NOW));
    const WriteLimiter above(
        WriteLimits{.max_per_day = MAX_WRITES_PER_DAY + 1});
    EXPECT_FALSE(above.allows(NOW));
    WriteLimiter huge(
        WriteLimits{.max_per_day = std::numeric_limits<std::uint64_t>::max()});
    EXPECT_FALSE(huge.reserve(NOW, LATER));
}

TEST(CommandCheck, Check9AnOrderReservesItsWrite) {
    Rig rig;
    rig.device.points[0].write_limits = WriteLimits{.max_per_day = 1};
    rig.limiter = WriteLimiter(rig.device.points[0].write_limits);
    EXPECT_TRUE(check_request(direct_float(1.0), rig.target(rig.setpoint),
                              rig.reads, NOW)
                    .order);
    // The first is queued, not sent: the second is refused.
    EXPECT_EQ(check_request(direct_float(1.0), rig.target(rig.setpoint),
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::RATE_LIMITED));
    rig.limiter.release(LATER);
    EXPECT_TRUE(check_request(direct_float(1.0), rig.target(rig.setpoint),
                              rig.reads, NOW)
                    .order);
}

TEST(CommandCheck, Check9TheReservationEndsAtTheRequestsExpiry) {
    Rig rig;
    rig.device.points[0].write_limits = WriteLimits{.max_per_day = 1};
    rig.limiter = WriteLimiter(rig.device.points[0].write_limits);
    scada_write_request first = direct_float(1.0);
    first.expiry_mono_ns = NOW + SECOND;
    EXPECT_TRUE(
        check_request(first, rig.target(rig.setpoint), rig.reads, NOW).order);
    EXPECT_EQ(check_request(direct_float(1.0), rig.target(rig.setpoint),
                            rig.reads, NOW + SECOND - 1)
                  .answer,
              rejected(Reason::RATE_LIMITED));
    EXPECT_TRUE(check_request(direct_float(1.0), rig.target(rig.setpoint),
                              rig.reads, NOW + SECOND)
                    .order);
}

TEST(CommandCheck, Check9WriteLimitsWithNoLimiterRefuse) {
    // S3: fail closed.
    Rig rig;
    rig.device.points[0].write_limits = WriteLimits{.max_per_day = 10};
    CheckTarget target = rig.target(rig.setpoint);
    target.limiter = nullptr;
    EXPECT_EQ(check_request(direct_float(1.0), target, rig.reads, NOW).answer,
              rejected(Reason::RATE_LIMITED));
    rig.device.points[0].write_limits = WriteLimits{.min_interval_ns = 1};
    EXPECT_EQ(check_request(direct_float(1.0), target, rig.reads, NOW).answer,
              rejected(Reason::RATE_LIMITED));
    rig.device.points[0].write_limits = WriteLimits{};
    EXPECT_TRUE(check_request(direct_float(1.0), target, rig.reads, NOW).order);
}

// --- Check 4: exact limits (PR 193 M1) --------------------------------------

// An INT64 (or UINT64) setpoint on the double point's register, raw 64 bit,
// with `limits`.
CompiledOutput integer_setpoint(Rig& rig, tag::TagType type,
                                OutputLimits limits) {
    CompiledPoint& point = rig.device.points[2];
    point.rules.tag_type = type;
    point.rules.raw_kind =
        type == tag::TagType::INT64 ? RawKind::SIGNED : RawKind::UNSIGNED;
    return CompiledOutput{.name = "count.cmd",
                          .point = 2,
                          .kind = OutputKind::SETPOINT,
                          .limits = std::move(limits),
                          .raw_width = 64,
                          .fail_safe = test::HOLD_FAIL_SAFE};
}

bool accepts_int(Rig& rig, const CompiledOutput& output, std::int64_t value) {
    return check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_INT64,
                              std::bit_cast<std::uint64_t>(value)),
                         rig.target(output), rig.reads, NOW)
        .order;
}

bool accepts_uint(Rig& rig, const CompiledOutput& output, std::uint64_t value) {
    return check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_UINT64, value),
                         rig.target(output), rig.reads, NOW)
        .order;
}

constexpr std::int64_t TWO_53 = std::int64_t{1} << 53;

TEST(CommandCheck, Check4Int64BoundsAround2To53AreExact) {
    // The probe of M1: a minimum of 2^53 + 1 refuses 2^53.
    Rig rig;
    const CompiledOutput above =
        integer_setpoint(rig, tag::TagType::INT64,
                         OutputLimits{.min = int64_value(TWO_53 + 1),
                                      .max = int64_value(TWO_53 + 1)});
    EXPECT_FALSE(accepts_int(rig, above, TWO_53));
    EXPECT_TRUE(accepts_int(rig, above, TWO_53 + 1));
    EXPECT_FALSE(accepts_int(rig, above, TWO_53 + 2));
    const CompiledOutput below =
        integer_setpoint(rig, tag::TagType::INT64,
                         OutputLimits{.min = int64_value(-TWO_53 - 1),
                                      .max = int64_value(TWO_53 - 1)});
    EXPECT_TRUE(accepts_int(rig, below, TWO_53 - 1));
    EXPECT_FALSE(accepts_int(rig, below, TWO_53));
    EXPECT_TRUE(accepts_int(rig, below, -TWO_53 - 1));
    EXPECT_FALSE(accepts_int(rig, below, -TWO_53 - 2));
    // A range compares the same way.
    const CompiledOutput range = integer_setpoint(
        rig, tag::TagType::INT64,
        OutputLimits{.ranges = {ValueRange{.lo = int64_value(TWO_53 + 1),
                                           .hi = int64_value(TWO_53 + 3)}}});
    EXPECT_FALSE(accepts_int(rig, range, TWO_53));
    EXPECT_TRUE(accepts_int(rig, range, TWO_53 + 3));
    EXPECT_FALSE(accepts_int(rig, range, TWO_53 + 4));
}

TEST(CommandCheck, Check4TheEndsOfInt64AndUint64AreExact) {
    Rig rig;
    constexpr std::int64_t LOWEST = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t HIGHEST = std::numeric_limits<std::int64_t>::max();
    constexpr std::uint64_t TOP = std::numeric_limits<std::uint64_t>::max();
    const CompiledOutput ends = integer_setpoint(
        rig, tag::TagType::INT64,
        OutputLimits{.min = int64_value(LOWEST), .max = int64_value(HIGHEST)});
    EXPECT_TRUE(accepts_int(rig, ends, LOWEST));
    EXPECT_TRUE(accepts_int(rig, ends, HIGHEST));
    const CompiledOutput inside =
        integer_setpoint(rig, tag::TagType::INT64,
                         OutputLimits{.min = int64_value(LOWEST + 1),
                                      .max = int64_value(HIGHEST - 1)});
    EXPECT_FALSE(accepts_int(rig, inside, LOWEST));
    EXPECT_FALSE(accepts_int(rig, inside, HIGHEST));
    const CompiledOutput top = integer_setpoint(
        rig, tag::TagType::UINT64, OutputLimits{.max = uint64_value(TOP)});
    EXPECT_TRUE(accepts_uint(rig, top, TOP));
    const CompiledOutput under = integer_setpoint(
        rig, tag::TagType::UINT64, OutputLimits{.max = uint64_value(TOP - 1)});
    EXPECT_FALSE(accepts_uint(rig, under, TOP));
    EXPECT_TRUE(accepts_uint(rig, under, TOP - 1));
}

TEST(CommandCheck, Check4ANaNBoundRefusesEveryValue) {
    // Fail closed: the compile step refuses it, and the check if reached.
    Rig rig;
    const TagValue nan =
        float64_value(std::numeric_limits<double>::quiet_NaN());
    const auto check = [&](double value) {
        return check_request(direct_float(value), rig.target(rig.setpoint),
                             rig.reads, NOW)
            .answer;
    };
    rig.setpoint.limits = OutputLimits{.min = nan};
    EXPECT_EQ(check(1.0), rejected(Reason::INVALID_VALUE));
    rig.setpoint.limits = OutputLimits{.max = nan};
    EXPECT_EQ(check(1.0), rejected(Reason::INVALID_VALUE));
    rig.setpoint.limits = OutputLimits{
        .ranges = {ValueRange{.lo = float64_value(0.0), .hi = nan}}};
    EXPECT_EQ(check(1.0), rejected(Reason::INVALID_VALUE));
    // An integer target against a NaN bound too.
    const CompiledOutput integer =
        integer_setpoint(rig, tag::TagType::INT64, OutputLimits{.min = nan});
    EXPECT_FALSE(accepts_int(rig, integer, 0));
}

// --- Check 4: more of the kinds (PR 193 S4, S5) -----------------------------

TEST(CommandCheck, Check4OnOnlyOnADoubleRefusesOpen) {
    Rig rig;
    rig.breaker_cmd.on_only = true;
    EXPECT_EQ(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 1).answer,
              rejected(Reason::INVALID_VALUE));
    EXPECT_TRUE(auto_direct(rig, rig.breaker_cmd, SCADA_TYPE_INT64, 2).order);
}

TEST(CommandCheck, Check4AWriteTypeGivesBothTheKindAndTheWidth) {
    // S5: the read type is int16 with gain 0.1; a `write.type` of uint8
    // makes the write's raw value an unsigned 8-bit one.
    Rig rig;
    rig.setpoint.write_type = WriteType{.kind = RawKind::UNSIGNED, .width = 8};
    const CheckOutcome outcome = check_request(
        direct_float(25.5), rig.target(rig.setpoint), rig.reads, NOW);
    ASSERT_TRUE(outcome.order);
    EXPECT_EQ(outcome.value.raw.kind, RawKind::UNSIGNED);
    EXPECT_EQ(outcome.value.raw.width, 8U);
    EXPECT_EQ(outcome.value.raw.pattern, 255U);
    // 25.6 is 256: inside int16, outside uint8.
    EXPECT_EQ(check_request(direct_float(25.6), rig.target(rig.setpoint),
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::INVALID_VALUE));
    // A negative value is outside the unsigned write type.
    EXPECT_EQ(check_request(direct_float(-1.0), rig.target(rig.setpoint),
                            rig.reads, NOW)
                  .answer,
              rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, AnOrderCarriesTheValueRequested) {
    Rig rig;
    const CheckOutcome outcome = check_request(
        direct_float(12.5), rig.target(rig.setpoint), rig.reads, NOW);
    ASSERT_TRUE(outcome.order);
    EXPECT_EQ(outcome.requested.type, tag::TagType::FLOAT64);
    EXPECT_EQ(outcome.requested.f, 12.5);
}

TEST(CommandCheck, Check3AnUnknownOperationIsRefused) {
    Rig rig;
    for (const std::uint8_t operation :
         {std::uint8_t{0}, std::uint8_t{6}, std::uint8_t{255}}) {
        scada_write_request request = direct_float(1.0);
        request.operation = operation;
        EXPECT_EQ(
            check_request(request, rig.target(rig.setpoint), rig.reads, NOW)
                .answer,
            rejected(Reason::WRONG_CONTROL_MODEL))
            << int{operation};
    }
}

TEST(CommandCheck, Check2AReadNowOfAWriteOnlyPointIsRefused) {
    Rig rig;
    CompiledPoint& level = rig.device.points[3];
    level.access = Access::WO;  // planned, but not readable (8.14)
    CheckTarget target = rig.target(rig.setpoint);
    target.output = nullptr;
    target.point = &level;
    EXPECT_EQ(
        check_request(with(SCADA_OP_READ_NOW, 0, 0), target, rig.reads, NOW)
            .answer,
        rejected(Reason::NOT_SUPPORTED));
}

// --- Check 4: the rate for AUTO and REMOTE (PR 193 M3) ----------------------

// The setpoint at 10 per second, the mode AUTO.
Rig& rated(Rig& rig) {
    rig.setpoint.limits.rate = 10.0;
    rig.reads.mode_reading = Reads::good_int(1);
    return rig;
}

Answer auto_to(Rig& rig, double value, std::int64_t now = NOW) {
    return check_request(direct_float(value, SCADA_SOURCE_AUTO),
                         rig.target(rig.setpoint), rig.reads, now)
        .answer;
}

constexpr Answer PASSED{};  // an order: no answer yet

TEST(CommandCheck, Check4AStepWithinTheRateFromTheLastAcceptedPasses) {
    Rig rig;
    rated(rig).accepted =
        AcceptedValue{.value = float64_value(50.0), .at_ns = NOW - SECOND};
    EXPECT_EQ(auto_to(rig, 60.0), PASSED);
    EXPECT_EQ(auto_to(rig, 40.0), PASSED);
    EXPECT_EQ(auto_to(rig, 60.5), rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(auto_to(rig, 39.5), rejected(Reason::INVALID_VALUE));
    // Two seconds allow 20.
    EXPECT_EQ(auto_to(rig, 70.0, NOW + SECOND), PASSED);
    EXPECT_EQ(auto_to(rig, 70.5, NOW + SECOND),
              rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(rig.reads.target_reads, 0);  // the reference was in hand
}

TEST(CommandCheck, Check4WithNoTimeElapsedOnlyTheSameValuePasses) {
    Rig rig;
    rated(rig).accepted =
        AcceptedValue{.value = float64_value(50.0), .at_ns = NOW};
    EXPECT_EQ(auto_to(rig, 50.0), PASSED);
    EXPECT_EQ(auto_to(rig, 50.1), rejected(Reason::INVALID_VALUE));
    // A reference later than now counts as no time elapsed.
    rig.accepted =
        AcceptedValue{.value = float64_value(50.0), .at_ns = NOW + SECOND};
    EXPECT_EQ(auto_to(rig, 50.0), PASSED);
    EXPECT_EQ(auto_to(rig, 50.1), rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4TheFirstWriteIgnoresLocalTimeOnly) {
    // #197: a target its driver wrote without a device time is GOOD with
    // LOCAL_TIME, and is the first write's reference.
    Rig rig;
    rated(rig);
    const auto from = [&](std::uint16_t flags) {
        rig.reads.target_reading = flagged(Reads::good_float(50.0), flags);
        return auto_to(rig, 60.0);
    };
    EXPECT_EQ(from(SCADA_FLAG_LOCAL_TIME), PASSED);
    EXPECT_EQ(from(SCADA_FLAG_STALE), rejected(Reason::INVALID_VALUE));
    // Ruling c59 (D-362): checks 5 and 6 ignore TIME_UNCERTAIN, the rate's
    // reference does not.
    EXPECT_EQ(from(SCADA_FLAG_TIME_UNCERTAIN), rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(from(SCADA_FLAG_LOCAL_TIME | SCADA_FLAG_TIME_UNCERTAIN),
              rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4TheFirstWriteStepsFromAGoodCurrentValue) {
    Rig rig;
    rated(rig).reads.target_reading = Reads::good_float(50.0);
    EXPECT_EQ(auto_to(rig, 60.0), PASSED);  // 1 s elapsed
    EXPECT_EQ(auto_to(rig, 60.5), rejected(Reason::INVALID_VALUE));
    EXPECT_EQ(rig.reads.target_reads, 2);
}

TEST(CommandCheck, Check4TheFirstWriteWithNoGoodCurrentValueIsRefused) {
    Rig rig;
    rated(rig);
    // Absent (not found).
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
    TagReading bad = Reads::good_float(50.0);
    bad.value.quality = SCADA_QUALITY_BAD;
    rig.reads.target_reading = bad;
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
    TagReading uncertain = Reads::good_float(50.0);
    uncertain.value.quality = SCADA_QUALITY_UNCERTAIN;
    rig.reads.target_reading = uncertain;
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
    TagReading flagged = Reads::good_float(50.0);
    flagged.value.quality_flags = SCADA_FLAG_OWNER_DOWN;
    rig.reads.target_reading = flagged;
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
    // Of another type: an INT64 0 has the bits of 0.0.
    rig.reads.target_reading = Reads::good_int(0);
    EXPECT_EQ(auto_to(rig, 0.0), rejected(Reason::INVALID_VALUE));
    // A failed read, whatever its value holds.
    TagReading failed = Reads::good_float(50.0);
    failed.code = SCADA_E_NOT_FOUND;
    rig.reads.target_reading = failed;
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
}

TEST(CommandCheck, Check4TheRateServesAutoAndRemoteNotTheOperator) {
    Rig rig;
    rig.setpoint.limits.rate = 10.0;
    rig.accepted = AcceptedValue{.value = float64_value(0.0), .at_ns = NOW};
    // The operator's rate is scada-cmd's (D-150).
    EXPECT_TRUE(check_request(direct_float(90.0), rig.target(rig.setpoint),
                              rig.reads, NOW)
                    .order);
    rig.reads.mode_reading =
        Reads::good_int(static_cast<std::int64_t>(OutputMode::REMOTE));
    EXPECT_EQ(check_request(direct_float(90.0, SCADA_SOURCE_REMOTE),
                            rig.target(rig.setpoint), rig.reads, NOW)
                  .answer,
              rejected(Reason::INVALID_VALUE));
    EXPECT_TRUE(check_request(direct_float(0.0, SCADA_SOURCE_REMOTE),
                              rig.target(rig.setpoint), rig.reads, NOW)
                    .order);
}

TEST(CommandCheck, Check4AnIntegerStepIsExact) {
    // |INT64_MAX - INT64_MIN| does not overflow, and a step above 2^53 is
    // not rounded.
    Rig rig;
    const CompiledOutput output =
        integer_setpoint(rig, tag::TagType::INT64, OutputLimits{.rate = 1.0});
    rig.reads.mode_reading = Reads::good_int(1);
    const auto auto_int = [&](std::int64_t value) {
        return check_request(
                   with(SCADA_OP_DIRECT, SCADA_TYPE_INT64,
                        std::bit_cast<std::uint64_t>(value), SCADA_SOURCE_AUTO),
                   rig.target(output), rig.reads, NOW)
            .order;
    };
    rig.accepted = AcceptedValue{
        .value = int64_value(std::numeric_limits<std::int64_t>::min()),
        .at_ns = NOW - SECOND};
    EXPECT_FALSE(auto_int(std::numeric_limits<std::int64_t>::max()));
    rig.accepted->value = int64_value(TWO_53);
    EXPECT_TRUE(auto_int(TWO_53 + 1));
    EXPECT_FALSE(auto_int(TWO_53 + 2));
    EXPECT_TRUE(auto_int(TWO_53 - 1));
    // 2^53 + 1 is no double: rounded, the step to 2^53 + 2 would be 2.
    rig.accepted->value = int64_value(TWO_53 + 1);
    EXPECT_TRUE(auto_int(TWO_53 + 2));
}

TEST(CommandCheck, Check4AUint64StepDownIsItsSize) {
    Rig rig;
    const CompiledOutput output =
        integer_setpoint(rig, tag::TagType::UINT64, OutputLimits{.rate = 1.0});
    rig.reads.mode_reading = Reads::good_int(1);
    rig.accepted =
        AcceptedValue{.value = uint64_value(10), .at_ns = NOW - SECOND};
    const auto auto_uint = [&](std::uint64_t value) {
        return check_request(with(SCADA_OP_DIRECT, SCADA_TYPE_UINT64, value,
                                  SCADA_SOURCE_AUTO),
                             rig.target(output), rig.reads, NOW)
            .order;
    };
    EXPECT_TRUE(auto_uint(9));
    EXPECT_FALSE(auto_uint(8));
    EXPECT_TRUE(auto_uint(11));
}

TEST(CommandCheck, Check4ANaNRateRefuses) {
    Rig rig;
    rated(rig).setpoint.limits.rate = std::numeric_limits<double>::quiet_NaN();
    rig.accepted = AcceptedValue{.value = float64_value(50.0), .at_ns = NOW};
    EXPECT_EQ(auto_to(rig, 50.0), rejected(Reason::INVALID_VALUE));
}

// --- Check 6: the panel's polarity (PR 193 M2) ------------------------------

TEST(CommandCheck, Check6APanelActiveAtFalseIsLocalWhenItReadsFalse) {
    Rig rig;
    rig.setpoint.local_blocks_auto = true;
    rig.reads.mode_reading = Reads::good_int(1);
    const Answer local{.status = SCADA_RESULT_NOT_AUTHORISED,
                       .reason = Reason::LOCAL_AUTHORITY};
    const auto auto_with = [&](bool panel) {
        rig.reads.panel_reading = Reads::good_bool(panel);
        return check_request(direct_float(1.0, SCADA_SOURCE_AUTO),
                             rig.target(rig.setpoint), rig.reads, NOW)
            .answer;
    };
    ASSERT_TRUE(rig.setpoint.panel_active);  // the default
    EXPECT_EQ(auto_with(true), local);
    EXPECT_EQ(auto_with(false), PASSED);
    rig.setpoint.panel_active = false;
    EXPECT_EQ(auto_with(false), local);
    EXPECT_EQ(auto_with(true), PASSED);
}

// --- The order of the checks ------------------------------------------------

TEST(CommandCheck, TheFirstFailingCheckAnswers) {
    // Every check from 3 on fails at once; each fix lets the next answer.
    Rig rig;
    rig.reads.mode_reading = Reads::good_int(1);  // AUTO, not MANUAL
    rig.limiter = WriteLimiter(WriteLimits{.min_interval_ns = SECOND});
    count_write(rig.limiter, NOW);
    scada_write_request request = direct_float(200.0);  // over the limit
    request.operation = SCADA_OP_SELECT;  // not on a direct output
    const auto now = [&] {
        return check_request(request,
                             rig.target(rig.setpoint, DeviceStatus::DEMOTED),
                             rig.reads, NOW)
            .answer;
    };
    EXPECT_EQ(now(), rejected(Reason::WRONG_CONTROL_MODEL));
    request.operation = SCADA_OP_DIRECT;
    EXPECT_EQ(now(), rejected(Reason::INVALID_VALUE));
    request.value = std::bit_cast<std::uint64_t>(50.0);
    EXPECT_EQ(now(), (Answer{.status = SCADA_RESULT_NOT_AUTHORISED}));
    rig.reads.mode_reading = Reads::good_int(2);
    EXPECT_EQ(now(), rejected(Reason::DEVICE_UNAVAILABLE));
    EXPECT_EQ(
        check_request(request, rig.target(rig.setpoint), rig.reads, NOW).answer,
        rejected(Reason::RATE_LIMITED));
}

// D-181 (8.3): which list, and the raw value of its VALUE steps.
const RawValue CONVERTED{.kind = RawKind::SIGNED, .width = 16, .pattern = 123};

WriteList one_step() {
    WriteList list;
    list.size = 1;
    return list;
}

// The value a target shows at a level is the one whose order sets it
// (D-411). A single: through its lists high is on, whatever `invert` says;
// with none, its converted value has `invert` applied (8.4).
TEST(OrderChoice, TheValueOfASingleAtALevelIsTheOneWhoseOrderSetsIt) {
    struct Case {
        std::uint8_t lists;
        bool invert;
        bool high;
        bool shown;
    };
    constexpr std::array<Case, 6> CASES{{{1, false, true, true},
                                         {1, false, false, false},
                                         {1, true, true, true},
                                         {0, false, true, true},
                                         {0, true, true, false},
                                         {0, true, false, true}}};
    CompiledPoint point;
    point.rules.tag_type = tag::TagType::BOOL;
    CompiledOutput output;
    output.kind = OutputKind::SINGLE;
    for (const Case& each : CASES) {
        point.rules.invert = each.invert;
        output.on.size = each.lists;
        output.off.size = each.lists;
        EXPECT_EQ(
            value_at_level(point, output, each.high).value_or(int64_value(0)).b,
            each.shown);
        EXPECT_TRUE(value_at_level(point, output, each.high).has_value());
    }
}

TEST(OrderChoice, TheValueOfADoubleAtALevelIsItsCode) {
    CompiledPoint point;
    CompiledOutput output;
    output.kind = OutputKind::DOUBLE;
    point.rules.tag_type = tag::TagType::BOOL;
    EXPECT_FALSE(value_at_level(point, output, true).has_value());
    point.rules.tag_type = tag::TagType::INT64;
    const TagValue none = int64_value(0);
    EXPECT_EQ(value_at_level(point, output, true).value_or(none).i,
              DOUBLE_CLOSED);
    EXPECT_EQ(value_at_level(point, output, false).value_or(none).i,
              DOUBLE_OPEN);
    output.kind = OutputKind::PULSE;
    EXPECT_FALSE(value_at_level(point, output, true).has_value());
}

TEST(OrderChoice, ASetpointSendsItsValueWithTheConvertedRawValue) {
    const CompiledOutput output{.name = "o", .kind = OutputKind::SETPOINT};
    const OrderChoice choice =
        order_choice(output, float64_value(12.3), CONVERTED);
    EXPECT_EQ(choice.list, OrderList::VALUE);
    EXPECT_EQ(choice.pattern, 123U);
    EXPECT_EQ(choice.width, 16U);
}

// A single without encodings sends the converted raw value check 4 gave
// (the target's invert and raw width applied), never a bare 1 or 0.
TEST(OrderChoice, ASingleWithoutEncodingsSendsItsConvertedValue) {
    const CompiledOutput output{.name = "o", .kind = OutputKind::SINGLE};
    const OrderChoice closed =
        order_choice(output, bool_value(true), CONVERTED);
    EXPECT_EQ(closed.list, OrderList::VALUE);
    EXPECT_EQ(closed.pattern, 123U);
    EXPECT_EQ(closed.width, 16U);
}

// The list an order of an output of `kind` with encodings sends for
// `value`.
OrderList list_of(OutputKind kind, const TagValue& value) {
    CompiledOutput output{.name = "o", .kind = kind};
    output.on = one_step();
    return order_choice(output, value, CONVERTED).list;
}

// The order a configured value sends (the fail-safe data, DI 8.13): one of
// the kind's values only, on a list the output has.
TEST(FixedOrder, AConfiguredValueSendsOnlyAListTheOutputHas) {
    CompiledPoint point;
    point.rules.tag_type = tag::TagType::BOOL;
    point.rules.raw_kind = RawKind::BOOL;
    CompiledOutput output{.name = "o", .kind = OutputKind::SINGLE};
    output.on = one_step();
    // On is sent by its list; off has none.
    EXPECT_EQ(fixed_order(point, output, bool_value(true))
                  .value_or(OrderChoice{.list = OrderList::VALUE})
                  .list,
              OrderList::ON);
    EXPECT_FALSE(fixed_order(point, output, bool_value(false)).has_value());
    EXPECT_FALSE(has_list(output, OrderList::OFF));
    EXPECT_FALSE(has_list(output, OrderList::VALUE));
    output.off = one_step();
    EXPECT_TRUE(has_list(output, OrderList::OFF));
    EXPECT_EQ(fixed_order(point, output, bool_value(false))
                  .value_or(OrderChoice{})
                  .list,
              OrderList::OFF);
    // Not one of the kind's values: an on-only single has no off, and a
    // value of another type is none.
    output.on_only = true;
    EXPECT_FALSE(fixed_order(point, output, bool_value(false)).has_value());
    EXPECT_FALSE(fixed_order(point, output, int64_value(1)).has_value());
    // A value not of the target's tag type is none, though the kind takes it.
    point.rules.tag_type = tag::TagType::INT64;
    EXPECT_FALSE(fixed_order(point, output, bool_value(true)).has_value());
}

TEST(OrderChoice, ASingleAndADoubleSendTheirOnOrOffList) {
    EXPECT_EQ(list_of(OutputKind::SINGLE, bool_value(true)), OrderList::ON);
    EXPECT_EQ(list_of(OutputKind::SINGLE, bool_value(false)), OrderList::OFF);
    EXPECT_EQ(list_of(OutputKind::DOUBLE, int64_value(2)), OrderList::ON);
    EXPECT_EQ(list_of(OutputKind::DOUBLE, int64_value(1)), OrderList::OFF);
}

TEST(OrderChoice, AStepAPulseAndATriggerSendTheirOnOrOffList) {
    CompiledOutput output{.name = "o", .kind = OutputKind::STEP};
    output.on = one_step();
    const auto list = [&output](const TagValue& value) {
        return order_choice(output, value, CONVERTED).list;
    };
    EXPECT_EQ(list(int64_value(1)), OrderList::ON);
    EXPECT_EQ(list(int64_value(-1)), OrderList::OFF);
    output.kind = OutputKind::PULSE;
    EXPECT_EQ(list(bool_value(true)), OrderList::ON);
    output.kind = OutputKind::TRIGGER;
    EXPECT_EQ(list(bool_value(true)), OrderList::ON);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,misc-non-private-member-variables-in-classes)

}  // namespace
}  // namespace scada::driver
