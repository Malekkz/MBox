// The rules of gateway selections (driver interface contract 8.6; D-184).
// Review by a person: command handling.

#include "scada/driver/selection.h"

#include "scada/driver/command_check.h"
#include "scada/tag/scada_tag.h"

#include <cstdint>
#include <optional>

namespace scada::driver {

namespace {

Answer rejected(Reason reason) noexcept {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

// Same request id, source and user.
bool same_holder(const scada_write_request& request,
                 const Selection& held) noexcept {
    return request.source == held.source && request.user_id == held.user_id;
}

}  // namespace

SelectionEnd lapse(const Selection& selection, std::int64_t now_ns,
                   const TagReading& mode, std::uint64_t epoch) noexcept {
    if (!live(selection, now_ns)) {
        return SelectionEnd::TIMEOUT;
    }
    // Check 5's mask: LOCAL_TIME and TIME_UNCERTAIN are no change of the mode
    // (ruling c59, D-362).
    const std::uint16_t flags = authority_flags(mode.value.quality_flags);
    if (mode.code == SCADA_OK && (flags & SCADA_FLAG_OWNER_DOWN) != 0) {
        return SelectionEnd::OWNER_DOWN;
    }
    if (mode.code != SCADA_OK || mode.value.type != SCADA_TYPE_INT64 ||
        mode.value.quality != SCADA_QUALITY_GOOD || flags != 0 ||
        mode.value.change_count != selection.mode_changes ||
        mode.value.value != selection.mode_value) {
        return SelectionEnd::MODE_CHANGE;
    }
    if (epoch != selection.epoch) {
        return SelectionEnd::DEVICE_RESTART;
    }
    return SelectionEnd::NONE;
}

SelectionVerdict selection_rule(const scada_write_request& request,
                                const std::optional<Selection>& held) noexcept {
    switch (request.operation) {
        case SCADA_OP_SELECT:
            if (held) {
                return {.answer = rejected(Reason::ALREADY_SELECTED)};  // 1
            }
            return {};
        case SCADA_OP_OPERATE:
        case SCADA_OP_CANCEL: {
            const bool cancel = request.operation == SCADA_OP_CANCEL;
            if (!held) {
                if (cancel) {
                    // Rule 6: nothing is sent.
                    return {.answer =
                                Answer{.status = SCADA_RESULT_OK,
                                       .reason = Reason::NOTHING_TO_CANCEL}};
                }
                return {.answer = rejected(Reason::NOT_SELECTED)};
            }
            if (request.select_request_id != held->request_id) {
                return {.answer = rejected(Reason::NOT_SELECTED)};  // rule 2
            }
            // Q5: the value by its type and bit pattern.
            if (!same_holder(request, *held) ||
                (!cancel && (request.value_type != held->value_type ||
                             request.value != held->value))) {
                // Rule 2; the selection stays (Q3).
                return {.answer = rejected(Reason::SELECTION_MISMATCH)};
            }
            if (cancel) {
                return {.answer = Answer{.status = SCADA_RESULT_OK},
                        .names = true};
            }
            return {.answer = std::nullopt, .names = true};
        }
        case SCADA_OP_DIRECT:
            if (held) {
                // Rule 4: no AUTO write on an output an operator holds.
                return {.answer = rejected(Reason::SELECTED)};
            }
            return {};
        default:
            return {};
    }
}

}  // namespace scada::driver
