#include "scada/driver/write_outcome.h"

#include "scada/driver/command_check.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"
#include "scada/tag/scada_tag.h"

#include <cstdint>
#include <optional>

namespace scada::driver {

namespace {

// The reasons of 8.8 a device can give for a refusal; every other one is
// the framework's own (a check, a selection, the connection) and never
// passes through from a protocol (the review of PR 210; D-180).
bool device_reason(std::uint16_t reason) noexcept {
    switch (static_cast<Reason>(reason)) {
        case Reason::WRONG_CONTROL_MODEL:
        case Reason::INVALID_VALUE:
        case Reason::SELECT_FAILED:
        case Reason::BUSY:
        case Reason::REJECTED_INTERLOCK:
        case Reason::REJECTED_SYNCHROCHECK:
        case Reason::REJECTED_LOCAL:
        case Reason::REJECTED_MODE:
        case Reason::NOT_SUPPORTED:
        case Reason::SELECT_EXPIRED:
            return true;
        default:
            return false;
    }
}

Answer rejected(Reason reason) noexcept {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

// The result of a write a gateway answered for its unit (annex A; ruling
// R-19 of the product owner, D-182): one it did not forward (Modbus 0x0A)
// reached nothing, REJECTED COMM_FAIL, which may be retried; one it
// forwarded and the unit did not answer (0x0B) may have been carried out,
// TIMEOUT NO_RESPONSE, as a write sent and not answered. Neither closes the
// connection: the stream is intact. `raw` is the gateway's code (DI 8.8).
Answer unreachable_write(bool forwarded, std::uint32_t raw) noexcept {
    return forwarded ? Answer{.status = SCADA_RESULT_TIMEOUT,
                              .reason = Reason::NO_RESPONSE,
                              .raw = raw}
                     : Answer{.status = SCADA_RESULT_REJECTED,
                              .reason = Reason::COMM_FAIL,
                              .raw = raw};
}

// Whether `decoded` is an exception the device or its gateway answered,
// whose code a result carries (DI 8.8, R-4: `raw` is the protocol's own
// code; #406).
bool exception_answer(const DecodeResult& decoded) noexcept {
    using Kind = DecodeResult::Kind;
    return decoded.kind == Kind::REFUSED || decoded.kind == Kind::BUSY ||
           decoded.kind == Kind::UNREACHABLE ||
           decoded.kind == Kind::TARGET_SILENT;
}

Answer partial(std::uint32_t raw) noexcept {
    return Answer{.status = SCADA_RESULT_DEVICE_ERROR,
                  .reason = Reason::PARTIAL,
                  .raw = raw};
}

// A first step's answer, as decoded.
StepVerdict answered(std::uint32_t step, std::uint32_t steps,
                     const DecodeResult& decoded) noexcept {
    using Kind = DecodeResult::Kind;
    switch (decoded.kind) {
        case Kind::WRITE_OK:
            return step + 1 < steps ? StepVerdict{.next = true}
                                    : StepVerdict{.answer = Answer{}};
        case Kind::BUSY:
            return StepVerdict{.answer = Answer{.status = SCADA_RESULT_REJECTED,
                                                .reason = Reason::BUSY,
                                                .raw = decoded.raw}};
        case Kind::UNREACHABLE:
            return StepVerdict{.answer = unreachable_write(false, decoded.raw)};
        case Kind::TARGET_SILENT:
            return StepVerdict{.answer = unreachable_write(true, decoded.raw)};
        case Kind::REFUSED:
            if (device_reason(decoded.reason)) {
                return StepVerdict{
                    .answer =
                        Answer{.status = SCADA_RESULT_REJECTED,
                               .reason = static_cast<Reason>(decoded.reason),
                               .raw = decoded.raw}};
            }
            return StepVerdict{.answer =
                                   Answer{.status = SCADA_RESULT_DEVICE_ERROR,
                                          .reason = Reason::DEVICE_FAULT,
                                          .raw = decoded.raw}};
        case Kind::SAMPLES:
        case Kind::SPLIT:
        case Kind::ABSENT:
        case Kind::DEVICE_INVALID:
        case Kind::BROKEN:
        case Kind::ECHO_MISMATCH:
            break;
    }
    // Not an answer a write has: whether it was executed is unknown.
    return StepVerdict{.answer = Answer{.status = SCADA_RESULT_TIMEOUT,
                                        .reason = Reason::NO_RESPONSE}};
}

}  // namespace

std::optional<Answer> refuse_at_execution(DeviceStatus state,
                                          bool epoch_moved) noexcept {
    if (epoch_moved) {
        // Not the device check 8 saw (D-151; the committee on 6b): a
        // reconnect or a restart since. RUNNING again is a restart.
        return rejected(state == DeviceStatus::RUNNING
                            ? Reason::DEVICE_UNAVAILABLE
                            : Reason::COMM_FAIL);
    }
    switch (state) {
        case DeviceStatus::RUNNING:
            return std::nullopt;
        case DeviceStatus::CONNECTING:
            return rejected(Reason::COMM_FAIL);
        case DeviceStatus::DISABLED:
        case DeviceStatus::MISMATCH:
            return rejected(Reason::CONFIG_MISMATCH);
        case DeviceStatus::INITIALISING:
        case DeviceStatus::DEMOTED:
        case DeviceStatus::REFUSING:
            return rejected(Reason::DEVICE_UNAVAILABLE);
    }
    return rejected(Reason::DEVICE_UNAVAILABLE);  // fail closed
}

StepVerdict judge_step(std::uint32_t step, std::uint32_t steps, StepEnd end,
                       const DecodeResult& decoded) noexcept {
    if (step > 0) {
        // 8.5: a list whose earlier write was applied. Only a write
        // accepted goes on; anything else ends it PARTIAL, the rest unsent.
        if (end == StepEnd::ANSWERED &&
            decoded.kind == DecodeResult::Kind::WRITE_OK) {
            return step + 1 < steps ? StepVerdict{.next = true}
                                    : StepVerdict{.answer = Answer{}};
        }
        const bool code = end == StepEnd::ANSWERED && exception_answer(decoded);
        return StepVerdict{.answer = partial(code ? decoded.raw : 0)};
    }
    switch (end) {
        case StepEnd::ANSWERED:
            return answered(step, steps, decoded);
        case StepEnd::NO_ANSWER:
        case StepEnd::SEND_PARTIAL:
        case StepEnd::CLOSED:
        case StepEnd::BROKEN:
            // Sent, at least in part: executed or not is unknown (8.8).
            return StepVerdict{.answer = Answer{.status = SCADA_RESULT_TIMEOUT,
                                                .reason = Reason::NO_RESPONSE}};
        case StepEnd::SEND_FAILED:
        case StepEnd::RECONNECT:
        case StepEnd::CLAIM_LOST:  // never posted: the stop answers it
            return StepVerdict{.answer = rejected(Reason::COMM_FAIL)};
        case StepEnd::EXPIRED:
            return StepVerdict{
                .answer = Answer{.status = SCADA_RESULT_EXPIRED,
                                 .reason = Reason::EXPIRED_BEFORE_SEND}};
        case StepEnd::NOT_ENCODED:
            return StepVerdict{.answer = rejected(Reason::NOT_SUPPORTED)};
    }
    return StepVerdict{.answer = Answer{.status = SCADA_RESULT_TIMEOUT,
                                        .reason = Reason::NO_RESPONSE}};
}

}  // namespace scada::driver
