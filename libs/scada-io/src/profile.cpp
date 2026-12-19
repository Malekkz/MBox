#include "scada/io/profile.h"

#include "scada/common/realtime.h"

#include <cmath>
#include <cstdint>
#include <numbers>

namespace scada::io {

namespace {

// SplitMix64's constants (B.3).
constexpr std::uint64_t GOLDEN = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t MIX_1 = 0xBF58476D1CE4E5B9ULL;
constexpr std::uint64_t MIX_2 = 0x94D049BB133111EBULL;
constexpr unsigned SHIFT_1 = 30;
constexpr unsigned SHIFT_2 = 27;
constexpr unsigned SHIFT_3 = 31;
// The 53 high bits of a 64-bit word, scaled into [0, 1).
constexpr unsigned UNIT_SHIFT = 11;
constexpr double UNIT_SCALE = 0x1.0p-53;
constexpr double TWO_PI = 2.0 * std::numbers::pi;
constexpr double HALF = 0.5;

}  // namespace

SCADA_RT double random_unit(std::uint32_t seed, std::uint64_t index) noexcept {
    // Unsigned arithmetic wraps modulo 2^64, as B.3 says.
    std::uint64_t word =
        static_cast<std::uint64_t>(seed) + ((index + 1) * GOLDEN);
    word = (word ^ (word >> SHIFT_1)) * MIX_1;
    word = (word ^ (word >> SHIFT_2)) * MIX_2;
    word = word ^ (word >> SHIFT_3);
    return static_cast<double>(word >> UNIT_SHIFT) * UNIT_SCALE;
}

namespace {

// u in [0, 1) onto [min, max], as B.3 writes it (0.26.1). Each operation
// is rounded on its own, in its own statement, so that no compiler fuses
// a multiply and an add (which would round once and give other bits).
// With min <= 0 <= max the two products have opposite signs and their sum
// cannot overflow; otherwise max - min has no sign change and cannot
// either. std::lerp is not used: the standard does not fix its formula.
SCADA_RT double in_range(double unit, double min, double max) noexcept {
    if (min <= 0 && max >= 0) {
        const double high = unit * max;
        const double rest = 1.0 - unit;
        const double low = rest * min;
        return high + low;
    }
    const double width = max - min;
    const double part = unit * width;
    return min + part;
}

}  // namespace

SCADA_RT double profile_value(const Profile& profile,
                              std::int64_t t_ns) noexcept {
    const std::int64_t elapsed = t_ns < 0 ? 0 : t_ns;
    // A period is at least 10 ms once compiled (B.3); `constant` has none.
    const std::int64_t period = profile.period_ns > 0 ? profile.period_ns : 1;
    switch (profile.type) {
        case ProfileType::CONSTANT:
            return profile.value;
        case ProfileType::RAMP: {
            const double fraction = static_cast<double>(elapsed % period) /
                                    static_cast<double>(period);
            return in_range(fraction, profile.min, profile.max);
        }
        case ProfileType::SINE: {
            // The phase is at most one period (B.3), so the sum fits.
            const std::int64_t position = (elapsed % period) + profile.phase_ns;
            const double angle = TWO_PI * static_cast<double>(position) /
                                 static_cast<double>(period);
            // sin is the C library's: not the same bits on every platform
            // (B.3).
            return in_range(HALF * (1.0 + std::sin(angle)), profile.min,
                            profile.max);
        }
        case ProfileType::SQUARE: {
            const double fraction = static_cast<double>(elapsed % period) /
                                    static_cast<double>(period);
            return fraction < profile.duty ? profile.max : profile.min;
        }
        case ProfileType::RANDOM: {
            const auto index = static_cast<std::uint64_t>(elapsed / period);
            return in_range(random_unit(profile.seed, index), profile.min,
                            profile.max);
        }
    }
    return profile.value;
}

}  // namespace scada::io
