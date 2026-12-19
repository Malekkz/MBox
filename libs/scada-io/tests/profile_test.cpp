// The simulator's profiles (configuration schemas contract B.3, 0.26): each
// type's value at chosen times, and `random`'s generator against
// SplitMix64's published first output.

#include "scada/io/profile.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t NS_MS = 1'000'000;
constexpr std::int64_t NS_S = 1'000'000'000;

TEST(IoProfile, ConstantIsItsValue) {
    const Profile profile{.type = ProfileType::CONSTANT, .value = 4.5};
    EXPECT_EQ(profile_value(profile, 0), 4.5);
    EXPECT_EQ(profile_value(profile, 123 * NS_S), 4.5);
}

TEST(IoProfile, RampRisesOverItsPeriodAndStartsAgain) {
    const Profile profile{
        .type = ProfileType::RAMP, .min = 10, .max = 20, .period_ns = NS_S};
    EXPECT_EQ(profile_value(profile, 0), 10);
    EXPECT_EQ(profile_value(profile, 500 * NS_MS), 15);
    EXPECT_EQ(profile_value(profile, NS_S), 10);
    EXPECT_EQ(profile_value(profile, 1250 * NS_MS), 12.5);
    // Before the open counts as the open.
    EXPECT_EQ(profile_value(profile, -NS_S), 10);
}

TEST(IoProfile, SineFollowsB3WithItsPhase) {
    const Profile profile{
        .type = ProfileType::SINE, .min = 0, .max = 2, .period_ns = 4 * NS_S};
    EXPECT_NEAR(profile_value(profile, 0), 1, 1e-12);
    EXPECT_NEAR(profile_value(profile, NS_S), 2, 1e-12);
    EXPECT_NEAR(profile_value(profile, 3 * NS_S), 0, 1e-12);
    Profile shifted = profile;
    shifted.phase_ns = NS_S;
    EXPECT_NEAR(profile_value(shifted, 0), 2, 1e-12);
}

TEST(IoProfile, SquareIsMaxForTheDutyThenMin) {
    const Profile profile{.type = ProfileType::SQUARE,
                          .min = 0,
                          .max = 1,
                          .period_ns = NS_S,
                          .duty = 0.25};
    EXPECT_EQ(profile_value(profile, 0), 1);
    EXPECT_EQ(profile_value(profile, 249 * NS_MS), 1);
    EXPECT_EQ(profile_value(profile, 250 * NS_MS), 0);
    EXPECT_EQ(profile_value(profile, NS_S + (100 * NS_MS)), 1);
}

// SplitMix64 from 0: its first outputs are 0xE220A8397B1DCDAF and
// 0x6E789E6AA1B965F4 (the reference generator's published sequence).
TEST(IoProfile, RandomUnitIsSplitMix64) {
    EXPECT_EQ(random_unit(0, 0),
              static_cast<double>(0xE220A8397B1DCDAFULL >> 11U) * 0x1.0p-53);
    EXPECT_EQ(random_unit(0, 1),
              static_cast<double>(0x6E789E6AA1B965F4ULL >> 11U) * 0x1.0p-53);
}

TEST(IoProfile, RandomHoldsOneValuePerPeriodInItsRange) {
    const Profile profile{.type = ProfileType::RANDOM,
                          .min = -5,
                          .max = 5,
                          .period_ns = NS_S,
                          .seed = 7};
    EXPECT_EQ(profile_value(profile, 0), profile_value(profile, 999 * NS_MS));
    EXPECT_NE(profile_value(profile, 0), profile_value(profile, NS_S));
    for (std::int64_t k = 0; k < 1000; ++k) {
        const double value = profile_value(profile, k * NS_S);
        EXPECT_GE(value, -5);
        EXPECT_LT(value, 5);
    }
    EXPECT_EQ(profile_value(profile, 3 * NS_S),
              std::lerp(-5.0, 5.0, random_unit(7, 3)));
}

void expect_finite_within(const Profile& profile, std::int64_t elapsed) {
    const double value = profile_value(profile, elapsed);
    EXPECT_TRUE(std::isfinite(value));
    EXPECT_GE(value, profile.min);
    EXPECT_LE(value, profile.max);
}

// The widest range B.3 allows: max - min is not finite, the value is.
TEST(IoProfile, AWideRangeStaysFiniteAndWithinItsEnds) {
    for (const ProfileType type :
         {ProfileType::RAMP, ProfileType::SINE, ProfileType::RANDOM}) {
        const Profile profile{
            .type = type, .min = -1.7e308, .max = 1.7e308, .period_ns = NS_S};
        for (const std::int64_t elapsed :
             {std::int64_t{0}, 250 * NS_MS, 999 * NS_MS}) {
            SCOPED_TRACE(elapsed);
            expect_finite_within(profile, elapsed);
        }
    }
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
