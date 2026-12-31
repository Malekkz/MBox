#ifndef SCADA_IO_SRC_HANDOVER_H
#define SCADA_IO_SRC_HANDOVER_H

// The hand-over of a channel's lines between two configurations (driver
// interface contract 13.5; #107 107-d2, D-404): what each line of the new
// channel keeps of the old one, by the backend's own bindings (F3). Review
// by a person: fail-safe output behaviour, restart behaviour.

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"

#include <cstddef>
#include <span>

namespace scada::io::detail {

// The number of points of `channel`, over its devices: the size of a
// classification's `out`.
[[nodiscard]] std::size_t points_of(
    const driver::CompiledChannel& channel) noexcept;

// IoHal::classify_change for every backend: `out[i]` for the point `i` of
// `next`. Two points are on the same physical line when their channels have
// the same backend and chip or device and the points the same line key (a
// digital `line`'s offset, or its name, the same form; an analog
// `channel`); a point of a disabled device is on none. On the same line:
// REPLACE when the direction, `active_low`, or the `bias` of a feedback
// input (CS 7.2) differs, since the electrical level then means another
// thing; else RECONFIGURE when any other key of the line differs (`bias`,
// `debounce`, `filter`, the clamp, a simulator's `profile`); else SAME.
// Every other point is REPLACE with no old point. `out` is sized to
// `next`'s points; an `out` of another size gets every entry REPLACE with
// no old point, so that no line is kept by mistake. No system call;
// nothing allocated.
void classify_lines(const driver::CompiledChannel& old,
                    const driver::CompiledChannel& next,
                    std::span<driver::LineChange> out) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_SRC_HANDOVER_H
