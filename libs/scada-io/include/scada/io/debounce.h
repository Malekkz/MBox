#ifndef SCADA_IO_DEBOUNCE_H
#define SCADA_IO_DEBOUNCE_H

// The debounce of a digital input in the decode (driver interface contract
// 13.1: "in the kernel where the controller supports it, else in the
// decode"; #524, D-350). One per line, kept in its channel's open state,
// so a live re-time, which ends no channel, carries it over (13.1).

#include "scada/common/realtime.h"

#include <cstdint>

namespace scada::io {

// The debounced level of one line, from its samples and their times on
// CLOCK_MONOTONIC. A duration, never a count of cycles: the level changes
// to the other one only when every sample since the first sample at it has
// been at it, and at least the duration has passed since that first sample.
// A sample back at the current level cancels the change. The first sample
// after construction or `reset` is taken at once. With a duration of 0 every
// sample passes as it is. Plain values: no allocation, no system call.
class LineDebounce {
public:
    // `period_ns`: the configured `debounce` (CS B.2, 0 to 1 s); a value
    // below 0 is taken as 0.
    explicit LineDebounce(std::int64_t period_ns = 0) noexcept
        : period_ns_(period_ns > 0 ? period_ns : 0) {}

    // The debounced level after the sample `raw` taken at `now_ns`.
    // Precondition: `now_ns` is a CLOCK_MONOTONIC time, so not negative,
    // and does not go back between two calls; then `now_ns` less the
    // pending change's start cannot overflow. A sample with an earlier time
    // than the pending change's first one is taken as no time passed.
    SCADA_RT [[nodiscard]] bool apply(bool raw, std::int64_t now_ns) noexcept;

    // Back to "just opened": the pending change is dropped and the next
    // sample is taken at once. For a failed read and a close (D-350).
    SCADA_RT void reset() noexcept;

    // The same line's state, its stable level and any change pending, with
    // `period_ns` as its duration: a RECONFIGURE of its `debounce` at a
    // hand-over (D-404), so that a change in progress is not lost.
    [[nodiscard]] LineDebounce with_period(
        std::int64_t period_ns) const noexcept {
        LineDebounce next = *this;
        next.period_ns_ = period_ns > 0 ? period_ns : 0;
        return next;
    }
    // The configured duration, in ns.
    [[nodiscard]] std::int64_t period_ns() const noexcept { return period_ns_; }
    // Whether a change to the other level is waiting for its duration.
    [[nodiscard]] bool pending() const noexcept { return pending_; }

private:
    std::int64_t period_ns_ = 0;
    std::int64_t pending_since_ns_ = 0;  // the first sample at the other level
    bool started_ = false;
    bool stable_ = false;
    bool pending_ = false;
};

}  // namespace scada::io

#endif  // SCADA_IO_DEBOUNCE_H
