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

SCADA_RT double profile_value(const Profile& profile,
                              std::int64_t t_ns) noexcept {
    const std::int64_t elapsed = t_ns < 0 ? 0 : t_ns;
    // A period is at least 10 ms once compiled (B.3); `constant` has none.
    const std::int64_t period = profile.period_ns > 0 ? profile.period_ns : 1;
    // std::lerp, not min + (max - min) * f: the difference of two finite
    // ends can overflow (min -1e308, max 1e308), and lerp stays within
    // [min, max] for f in [0, 1] whatever the ends.
    switch (profile.type) {
        case ProfileType::CONSTANT:
            return profile.value;
        case ProfileType::RAMP: {
            const double fraction = static_cast<double>(elapsed % period) /
                                    static_cast<double>(period);
            return std::lerp(profile.min, profile.max, fraction);
        }
        case ProfileType::SINE: {
            // The phase is at most one period (B.3), so the sum fits.
            const std::int64_t position = (elapsed % period) + profile.phase_ns;
            const double angle = TWO_PI * static_cast<double>(position) /
                                 static_cast<double>(period);
            return std::lerp(profile.min, profile.max,
                             HALF * (1.0 + std::sin(angle)));
        }
        case ProfileType::SQUARE: {
            const double fraction = static_cast<double>(elapsed % period) /
                                    static_cast<double>(period);
            return fraction < profile.duty ? profile.max : profile.min;
        }
        case ProfileType::RANDOM: {
            const auto index = static_cast<std::uint64_t>(elapsed / period);
            return std::lerp(profile.min, profile.max,
                             random_unit(profile.seed, index));
        }
    }
    return profile.value;
}

}  // namespace scada::io
