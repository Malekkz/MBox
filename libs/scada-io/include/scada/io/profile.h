#ifndef SCADA_IO_PROFILE_H
#define SCADA_IO_PROFILE_H

// The simulator's profile of an input (configuration schemas contract B.3,
// 0.26; #107, D-307): the raw value as a function of the time since its
// channel's latest open. Computed in the cycle: no allocation and no system
// call.

#include "scada/common/realtime.h"

#include <cstdint>

namespace scada::io {

enum class ProfileType : std::uint8_t {
    CONSTANT = 1,
    RAMP,
    SINE,
    SQUARE,
    RANDOM,
};

// The keys of a profile as B.3 gives them, each with its default. Which keys
// a type takes, and their ranges, are B.3's; `compile_profile` (describe.h)
// checks them, so a Profile here is always one B.3 allows.
// B.3's default for `duty`.
constexpr double DEFAULT_DUTY = 0.5;

struct Profile {
    ProfileType type = ProfileType::CONSTANT;
    double value = 0;
    double min = 0;
    double max = 0;
    std::int64_t period_ns = 0;
    std::int64_t phase_ns = 0;
    double duty = DEFAULT_DUTY;
    std::uint32_t seed = 0;
};

// The raw value of `profile` at `t_ns` nanoseconds after the channel's
// latest open (B.3). `t_ns` below 0 counts as 0.
SCADA_RT [[nodiscard]] double profile_value(const Profile& profile,
                                            std::int64_t t_ns) noexcept;

// B.3's `u(k)` for `random`: SplitMix64's output number `index` (B.3's k)
// from `seed`, as a binary64 in [0, 1). The same on every run and platform.
SCADA_RT [[nodiscard]] double random_unit(std::uint32_t seed,
                                          std::uint64_t index) noexcept;

}  // namespace scada::io

#endif  // SCADA_IO_PROFILE_H
