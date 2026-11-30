#ifndef SCADA_DRIVER_SELECTION_H
#define SCADA_DRIVER_SELECTION_H

// The gateway selections of select-before-operate (driver interface
// contract 8.6; decision D-184). Review by a person: command handling.
//
// The command thread keeps one selection per output. These are its rules,
// as pure functions of the selection, the request and what the thread read,
// so that a table of cases tests them; `CommandCore` keeps the table and
// applies them.

#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/tag/scada_tag.h"

#include <cstdint>
#include <optional>

namespace scada::driver {

// True while `selection` is live at `now_ns` (monotonic): made, and not
// past its timeout. Every use of a selection asks this (the committee on
// slice 7), so that one past its timeout is never acted on, whenever the
// thread last looked.
SCADA_RT [[nodiscard]] constexpr bool live(const Selection& selection,
                                           std::int64_t now_ns) noexcept {
    return selection.used && now_ns < selection.until_ns;
}

// Why the selection, used, ends now, or NONE while it holds: its timeout;
// a mode read (the read check 5 makes) that is not SCADA_OK, not GOOD with
// no flag but LOCAL_TIME, carries OWNER_DOWN, has another change count, or
// another value than at the SELECT (Q4); or a device epoch that moved
// (B1). OWNER_DOWN is named apart, as it is logged apart (Q6).
SCADA_RT [[nodiscard]] SelectionEnd lapse(const Selection& selection,
                                          std::int64_t now_ns,
                                          const TagReading& mode,
                                          std::uint64_t epoch) noexcept;

// Check 7 (8.6, rules 1, 2, 4 and 6) on `request`, its output's live
// selection being `held` (none: nullopt).
struct SelectionVerdict {
    // The answer at check 7: a refusal, or the OK of a CANCEL. None: the
    // request goes on to check 8.
    std::optional<Answer> answer;
    // The request names the live selection: an OPERATE with the same
    // request id, source, `user_id` and value, or a CANCEL with the same
    // request id, source and `user_id`. It ends the selection, whatever
    // the request's result (rule 3; Q2), even when an earlier check
    // refuses it.
    bool names = false;
};
SCADA_RT [[nodiscard]] SelectionVerdict selection_rule(
    const scada_write_request& request,
    const std::optional<Selection>& held) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_SELECTION_H
