// The locked-memory watch (lock_watch.h).

#include "scada/io/lock_watch.h"

#include <cstdint>

namespace scada::io {

std::uint64_t percent_of(std::uint64_t limit, std::uint64_t percent) noexcept {
    constexpr std::uint64_t HUNDRED = 100;
    // limit = 100 q + r, so limit * p / 100 = q p + r p / 100: q p is at most
    // limit, and r p is under 100 * 100.
    const std::uint64_t whole = limit / HUNDRED;
    const std::uint64_t rest = limit % HUNDRED;
    return (whole * percent) + (((rest * percent) + HUNDRED - 1) / HUNDRED);
}

LockWatchEvent LockWatch::look(std::uint64_t locked_bytes,
                               std::uint64_t limit_bytes) noexcept {
    if (limit_bytes == 0 || limit_bytes == UNLIMITED) {
        return LockWatchEvent::NONE;
    }
    if (armed_ && locked_bytes >= percent_of(limit_bytes, WARN_PERCENT)) {
        armed_ = false;
        return LockWatchEvent::NEAR_LIMIT;
    }
    if (!armed_ && locked_bytes < percent_of(limit_bytes, REARM_PERCENT)) {
        armed_ = true;
        return LockWatchEvent::REARMED;
    }
    return LockWatchEvent::NONE;
}

}  // namespace scada::io
