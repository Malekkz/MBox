// The result of an order the worker executes (driver interface contract
// 8.5, 8.7, 8.8; decision D-180): the refusal at execution and the verdict
// of each step, every PARTIAL rule included.

#include "scada/driver/write_outcome.h"

#include "scada/driver/command_check.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

namespace scada::driver {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

Answer of(std::uint8_t status, Reason reason, std::uint32_t raw = 0) {
    return Answer{.status = status, .reason = reason, .raw = raw};
}

DecodeResult decoded(DecodeResult::Kind kind, std::uint16_t reason = 0,
                     std::uint16_t raw = 0) {
    return DecodeResult{.kind = kind, .reason = reason, .raw = raw};
}

TEST(WriteOutcome, OnlyARunningDeviceWithItsEpochTakesTheOrder) {
    EXPECT_EQ(refuse_at_execution(DeviceStatus::RUNNING, false), std::nullopt);
    EXPECT_EQ(refuse_at_execution(DeviceStatus::CONNECTING, false),
              of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_EQ(refuse_at_execution(DeviceStatus::DISABLED, false),
              of(SCADA_RESULT_REJECTED, Reason::CONFIG_MISMATCH));
    EXPECT_EQ(refuse_at_execution(DeviceStatus::MISMATCH, false),
              of(SCADA_RESULT_REJECTED, Reason::CONFIG_MISMATCH));
    // INITIALISING is refused at execution, even in the start-up grace in
    // which check 8 lets a request through (D-180).
    for (const DeviceStatus state :
         {DeviceStatus::INITIALISING, DeviceStatus::DEMOTED,
          DeviceStatus::REFUSING}) {
        EXPECT_EQ(refuse_at_execution(state, false),
                  of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    }
}

TEST(WriteOutcome, AnEpochThatMovedRefusesTheOrder) {
    // A restart in between: RUNNING again, but not the device check 8 saw.
    EXPECT_EQ(refuse_at_execution(DeviceStatus::RUNNING, true),
              of(SCADA_RESULT_REJECTED, Reason::DEVICE_UNAVAILABLE));
    for (const DeviceStatus state :
         {DeviceStatus::CONNECTING, DeviceStatus::INITIALISING,
          DeviceStatus::DEMOTED, DeviceStatus::MISMATCH}) {
        EXPECT_EQ(refuse_at_execution(state, true),
                  of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    }
}

TEST(WriteOutcome, AFirstStepAcceptedBusyOrUnreachableEndsSo) {
    using Kind = DecodeResult::Kind;
    EXPECT_EQ(
        judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::WRITE_OK)).answer,
        of(SCADA_RESULT_OK, Reason::NONE));
    EXPECT_EQ(
        judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::BUSY, 0, 6)).answer,
        of(SCADA_RESULT_REJECTED, Reason::BUSY, 6));
    EXPECT_EQ(
        judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::UNREACHABLE, 0, 0x0A))
            .answer,
        of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL, 0x0A));
}

TEST(WriteOutcome, AnExceptionAnswerKeepsItsCodeInTheResult) {
    // DI 8.8 (R-4; #406): `raw` is the protocol's own code. A busy answer
    // and a gateway's two answers carry it, as a refusal does, at a first
    // step and in the PARTIAL of a later one; an answer that is no
    // exception carries none.
    using Kind = DecodeResult::Kind;
    for (const Kind kind :
         {Kind::BUSY, Kind::UNREACHABLE, Kind::TARGET_SILENT}) {
        EXPECT_EQ(judge_step(0, 1, StepEnd::ANSWERED, decoded(kind, 0, 0x2A))
                      .answer.raw,
                  0x2AU);
        EXPECT_EQ(
            judge_step(1, 2, StepEnd::ANSWERED, decoded(kind, 0, 0x2A)).answer,
            of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL, 0x2A));
    }
    EXPECT_EQ(
        judge_step(1, 2, StepEnd::ANSWERED, decoded(Kind::BROKEN, 0, 7)).answer,
        of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    EXPECT_EQ(
        judge_step(0, 1, StepEnd::NO_ANSWER, decoded(Kind::BUSY, 0, 6)).answer,
        of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
}

TEST(WriteOutcome, AWriteAGatewayForwardedAndGotNoAnswerForIsATimeOut) {
    // R-19 (D-182; DI 8.8, annex A 0x0B): the write may have been carried
    // out. 0x0A, not forwarded, stays REJECTED COMM_FAIL (above).
    using Kind = DecodeResult::Kind;
    EXPECT_EQ(judge_step(0, 1, StepEnd::ANSWERED,
                         decoded(Kind::TARGET_SILENT, 0, 0x0B))
                  .answer,
              of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE, 0x0B));
    EXPECT_EQ(judge_step(1, 2, StepEnd::ANSWERED,
                         decoded(Kind::TARGET_SILENT, 0, 0x0B))
                  .answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL, 0x0B));
}

TEST(WriteOutcome, AFirstStepRefusedKeepsTheDevicesReasonAndCode) {
    using Kind = DecodeResult::Kind;
    // A refusal with a REJECTED reason keeps it, with the raw code.
    EXPECT_EQ(
        judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::REFUSED, 22, 0x0503))
            .answer,
        of(SCADA_RESULT_REJECTED, Reason::REJECTED_LOCAL, 0x0503));
    // Any other reason is a device fault.
    EXPECT_EQ(judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::REFUSED, 31, 4))
                  .answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::DEVICE_FAULT, 4));
    EXPECT_EQ(judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::REFUSED, 40, 4))
                  .answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::DEVICE_FAULT, 4));
}

TEST(WriteOutcome, OnlyAReasonADeviceCanGivePassesThrough) {
    // The review of PR 210: a reason of the framework's own (a check, a
    // selection, the connection) from a protocol is a device fault.
    using Kind = DecodeResult::Kind;
    for (const Reason reason :
         {Reason::WRONG_CONTROL_MODEL, Reason::INVALID_VALUE,
          Reason::SELECT_FAILED, Reason::BUSY, Reason::REJECTED_INTERLOCK,
          Reason::REJECTED_SYNCHROCHECK, Reason::REJECTED_LOCAL,
          Reason::REJECTED_MODE, Reason::NOT_SUPPORTED,
          Reason::SELECT_EXPIRED}) {
        const auto code = static_cast<std::uint16_t>(reason);
        EXPECT_EQ(
            judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::REFUSED, code, 3))
                .answer,
            of(SCADA_RESULT_REJECTED, reason, 3))
            << code;
    }
    for (const Reason reason :
         {Reason::UNKNOWN_TARGET, Reason::NOT_SELECTED,
          Reason::ALREADY_SELECTED, Reason::SELECTION_MISMATCH,
          Reason::CONFIG_MISMATCH, Reason::RATE_LIMITED, Reason::COMM_FAIL,
          Reason::DEVICE_UNAVAILABLE, Reason::SELECTED}) {
        const auto code = static_cast<std::uint16_t>(reason);
        EXPECT_EQ(
            judge_step(0, 1, StepEnd::ANSWERED, decoded(Kind::REFUSED, code, 3))
                .answer,
            of(SCADA_RESULT_DEVICE_ERROR, Reason::DEVICE_FAULT, 3))
            << code;
    }
}

TEST(WriteOutcome, AFirstStepDecodedAsNoWriteAnswerIsNoResponse) {
    using Kind = DecodeResult::Kind;
    // A decode a write never has: executed or not is unknown.
    for (const Kind kind : {Kind::SAMPLES, Kind::SPLIT, Kind::ABSENT,
                            Kind::DEVICE_INVALID, Kind::BROKEN}) {
        EXPECT_EQ(judge_step(0, 1, StepEnd::ANSWERED, decoded(kind)).answer,
                  of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    }
}

TEST(WriteOutcome, AFirstStepThatMayHaveArrivedIsNoResponse) {
    for (const StepEnd end : {StepEnd::NO_ANSWER, StepEnd::SEND_PARTIAL,
                              StepEnd::CLOSED, StepEnd::BROKEN}) {
        const StepVerdict verdict = judge_step(0, 3, end, DecodeResult{});
        EXPECT_FALSE(verdict.next);
        EXPECT_EQ(verdict.answer,
                  of(SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE));
    }
}

TEST(WriteOutcome, AFirstStepThatNeverLeftSaysWhy) {
    EXPECT_EQ(judge_step(0, 2, StepEnd::SEND_FAILED, DecodeResult{}).answer,
              of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_EQ(judge_step(0, 2, StepEnd::RECONNECT, DecodeResult{}).answer,
              of(SCADA_RESULT_REJECTED, Reason::COMM_FAIL));
    EXPECT_EQ(judge_step(0, 2, StepEnd::EXPIRED, DecodeResult{}).answer,
              of(SCADA_RESULT_EXPIRED, Reason::EXPIRED_BEFORE_SEND));
    EXPECT_EQ(judge_step(0, 2, StepEnd::NOT_ENCODED, DecodeResult{}).answer,
              of(SCADA_RESULT_REJECTED, Reason::NOT_SUPPORTED));
}

TEST(WriteOutcome, AListGoesOnWhileEachWriteIsAccepted) {
    const DecodeResult accepted = decoded(DecodeResult::Kind::WRITE_OK);
    EXPECT_TRUE(judge_step(0, 3, StepEnd::ANSWERED, accepted).next);
    EXPECT_TRUE(judge_step(1, 3, StepEnd::ANSWERED, accepted).next);
    const StepVerdict last = judge_step(2, 3, StepEnd::ANSWERED, accepted);
    EXPECT_FALSE(last.next);
    EXPECT_EQ(last.answer, of(SCADA_RESULT_OK, Reason::NONE));
}

TEST(WriteOutcome, AnyFailureAfterAnAppliedWriteIsPartial) {
    // 8.5 and 8.7: every end of a later step but an accepted write, the
    // rest not sent.
    using Kind = DecodeResult::Kind;
    for (const StepEnd end :
         {StepEnd::NO_ANSWER, StepEnd::SEND_PARTIAL, StepEnd::SEND_FAILED,
          StepEnd::CLOSED, StepEnd::BROKEN, StepEnd::EXPIRED,
          StepEnd::NOT_ENCODED, StepEnd::RECONNECT}) {
        const StepVerdict verdict = judge_step(1, 3, end, DecodeResult{});
        EXPECT_FALSE(verdict.next);
        EXPECT_EQ(verdict.answer,
                  of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    }
    for (const Kind kind :
         {Kind::BUSY, Kind::UNREACHABLE, Kind::TARGET_SILENT, Kind::BROKEN}) {
        EXPECT_EQ(judge_step(2, 3, StepEnd::ANSWERED, decoded(kind)).answer,
                  of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL));
    }
    // A later refusal keeps the device's code.
    EXPECT_EQ(judge_step(1, 2, StepEnd::ANSWERED, decoded(Kind::REFUSED, 22, 7))
                  .answer,
              of(SCADA_RESULT_DEVICE_ERROR, Reason::PARTIAL, 7));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
