// The locked-memory watch of scada-io's main thread (#107 107-e2b): a
// WARNING when the memory it has locked reaches 75 % of its limit
// (RLIMIT_MEMLOCK, the unit's LimitMEMLOCK, D-312), once per episode; the
// rule re-arms when the locked memory falls below 70 %, so that a level that
// hovers at the threshold does not warn at every look.
#pragma once

#include <cstdint>

namespace scada::io {

// What one look decided.
enum class LockWatchEvent : std::uint8_t {
    NONE,        // nothing to log
    NEAR_LIMIT,  // at or above 75 % of the limit, armed: warn once
    REARMED,     // below 70 % after a warning: the next crossing warns again
};

// The rule, as a value with no input but its arguments: a pure function of
// the looks it is given, so that it is tested without a process.
class LockWatch {
public:
    // One look: `locked_bytes` the process's locked memory (VmLck),
    // `limit_bytes` its limit. A limit of 0 (nothing may be locked) or
    // `UNLIMITED` (RLIM_INFINITY) never warns and leaves the rule as it was.
    // Exact for every value: no multiplication can overflow.
    [[nodiscard]] LockWatchEvent look(std::uint64_t locked_bytes,
                                      std::uint64_t limit_bytes) noexcept;

    // Whether the next crossing warns.
    [[nodiscard]] bool armed() const noexcept { return armed_; }

    static constexpr std::uint64_t UNLIMITED = ~std::uint64_t{0};
    static constexpr std::uint64_t WARN_PERCENT = 75;
    static constexpr std::uint64_t REARM_PERCENT = 70;

private:
    bool armed_ = true;
};

// The smallest byte count that is at least `percent` % of `limit`:
// ceil(limit * percent / 100), computed without overflow. `percent` is at
// most 100.
[[nodiscard]] std::uint64_t percent_of(std::uint64_t limit,
                                       std::uint64_t percent) noexcept;

}  // namespace scada::io
