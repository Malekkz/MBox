#ifndef SCADA_DRIVER_WRITE_OUTCOME_H
#define SCADA_DRIVER_WRITE_OUTCOME_H

// The result of an order the worker executes (driver interface contract
// 8.5, 8.7, 8.8, 8.9; decision D-180), apart from the engine that runs it,
// so that every rule is in one place and a unit test reaches each one.
// Review by a person: this is command handling.
//
// An order is refused before its first byte when its device is not RUNNING
// or its epoch moved since check 8 read it (refuse_at_execution). Each step
// that runs then ends in one way (StepEnd); judge_step says whether the
// order goes on to its next step and, when it ends, its result. Every rule
// of PARTIAL is in judge_step: once a step of a list was sent, any failure
// of a later step is DEVICE_ERROR PARTIAL, and the rest is not sent (8.5).

#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"

#include <cstdint>
#include <optional>

namespace scada::driver {

// The result of an order whose device may not take it at execution, or
// nothing when it may: RUNNING with the epoch check 8 read. A device that
// is not connected, or one whose epoch moved and that is not RUNNING, is
// COMM_FAIL; one whose epoch moved and that is RUNNING again (a restart in
// between) is DEVICE_UNAVAILABLE; DISABLED and MISMATCH are
// CONFIG_MISMATCH; INITIALISING, DEMOTED and REFUSING are
// DEVICE_UNAVAILABLE. INITIALISING is refused here even during the start-up
// grace in which check 8 lets a request through (D-147, D-150, D-180).
SCADA_RT [[nodiscard]] std::optional<Answer> refuse_at_execution(
    DeviceStatus state, bool epoch_moved) noexcept;

// How one step of an order ended.
enum class StepEnd : std::uint8_t {
    ANSWERED = 1,  // a complete answer; its decode says which
    NO_ANSWER,     // sent whole, no answer by the step's deadline
    SEND_PARTIAL,  // only part of the frame left: a byte may have arrived
    SEND_FAILED,   // nothing of this step left: the connection failed
    CLOSED,        // sent whole, the connection closed before an answer
    BROKEN,        // an answer that is not one (7.1)
    EXPIRED,       // the request expired before this step (8.7, check 11)
    NOT_ENCODED,   // the protocol cannot encode this step
    RECONNECT,     // the order was ended by a new connection (8.6 rule 3)
    CLAIM_LOST,    // the stop took the order first: nothing sent, no end
};

// What a step's end means for its order. `next`: the order goes on to its
// next step; otherwise it ends with `answer`.
struct StepVerdict {
    bool next = false;
    Answer answer{};
};

// The verdict of step `step` (from 0) of an order of `steps` that ended as
// `end`, with `decoded` its answer's decode for ANSWERED (8.5, 8.7, 8.8):
// - the first step: an answer as decoded (WRITE_OK, REJECTED BUSY,
//   REFUSED with the protocol's reason and raw code when it is a reason a
//   device can give, DEVICE_ERROR DEVICE_FAULT for any other (a reason of
//   the framework's own never passes through), UNREACHABLE, a gateway that did
//   not forward it, as COMM_FAIL; TARGET_SILENT, one that forwarded it and got
//   no answer, as TIMEOUT NO_RESPONSE: R-19, D-182);
//   TIMEOUT
//   NO_RESPONSE when the write may have arrived (no answer, a partial send,
//   a close after the send, a broken answer); COMM_FAIL when nothing left
//   (a failed send, a reconnect); EXPIRED EXPIRED_BEFORE_SEND; NOT_SUPPORTED
//   when it cannot be encoded.
// - a later step: every end but WRITE_OK is DEVICE_ERROR PARTIAL, with the
//   device's raw code of a refusal.
// - the last step's WRITE_OK ends the order OK; an earlier one goes on.
SCADA_RT [[nodiscard]] StepVerdict judge_step(
    std::uint32_t step, std::uint32_t steps, StepEnd end,
    const DecodeResult& decoded) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_WRITE_OUTCOME_H
