// The locked-memory watch's rule (#107 107-e2b): 75 % warns once, below 70 %
// re-arms, no limit never warns, and the thresholds are exact.

#include "scada/io/lock_watch.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace scada::io {
namespace {

constexpr std::uint64_t LIMIT = 301989888;  // 288 MiB, D-312

TEST(LockWatchPercent, IsTheCeilingOfTheExactShare) {
    EXPECT_EQ(percent_of(100, 75), 75U);
    EXPECT_EQ(percent_of(101, 75), 76U);  // 75.75
    EXPECT_EQ(percent_of(4, 75), 3U);
    EXPECT_EQ(percent_of(1, 75), 1U);  // 0.75
    EXPECT_EQ(percent_of(LIMIT, 75), 226492416U);
    EXPECT_EQ(percent_of(LIMIT, 70), 211392922U);  // 211392921.6
}

TEST(LockWatchPercent, DoesNotOverflowAtTheLargestLimit) {
    constexpr std::uint64_t BIG = LockWatch::UNLIMITED - 1;
    // (2^64 - 2) * 0.75 = 13835058055282163710.5, rounded up.
    EXPECT_EQ(percent_of(BIG, 75), 13835058055282163711U);
    EXPECT_EQ(percent_of(BIG, 100), BIG);
}

TEST(LockWatch, ExactlySeventyFivePercentWarns) {
    LockWatch watch;
    EXPECT_EQ(watch.look(percent_of(LIMIT, 75), LIMIT),
              LockWatchEvent::NEAR_LIMIT);
    EXPECT_FALSE(watch.armed());
}

TEST(LockWatch, JustBelowSeventyFivePercentDoesNot) {
    LockWatch watch;
    EXPECT_EQ(watch.look(percent_of(LIMIT, 75) - 1, LIMIT),
              LockWatchEvent::NONE);
    EXPECT_TRUE(watch.armed());
}

TEST(LockWatch, WarnsOnceUntilItFallsBelowSeventyPercent) {
    LockWatch watch;
    const std::uint64_t warn = percent_of(LIMIT, 75);
    const std::uint64_t rearm = percent_of(LIMIT, 70);
    EXPECT_EQ(watch.look(warn, LIMIT), LockWatchEvent::NEAR_LIMIT);
    EXPECT_EQ(watch.look(LIMIT, LIMIT), LockWatchEvent::NONE);
    EXPECT_EQ(watch.look(warn, LIMIT), LockWatchEvent::NONE);
    // Exactly 70 % is not below it: still disarmed.
    EXPECT_EQ(watch.look(rearm, LIMIT), LockWatchEvent::NONE);
    EXPECT_FALSE(watch.armed());
    EXPECT_EQ(watch.look(rearm - 1, LIMIT), LockWatchEvent::REARMED);
    EXPECT_TRUE(watch.armed());
    EXPECT_EQ(watch.look(rearm - 1, LIMIT), LockWatchEvent::NONE);
    EXPECT_EQ(watch.look(warn, LIMIT), LockWatchEvent::NEAR_LIMIT);
}

TEST(LockWatch, BetweenSeventyAndSeventyFiveNeitherWarnsNorRearms) {
    LockWatch watch;
    const std::uint64_t between = percent_of(LIMIT, 72);
    EXPECT_EQ(watch.look(between, LIMIT), LockWatchEvent::NONE);
    EXPECT_TRUE(watch.armed());
    EXPECT_EQ(watch.look(LIMIT, LIMIT), LockWatchEvent::NEAR_LIMIT);
    EXPECT_EQ(watch.look(between, LIMIT), LockWatchEvent::NONE);
    EXPECT_FALSE(watch.armed());
}

TEST(LockWatch, NoLimitNeverWarnsAndKeepsItsState) {
    LockWatch watch;
    constexpr std::uint64_t LOCKED = LIMIT;
    EXPECT_EQ(watch.look(LOCKED, LockWatch::UNLIMITED), LockWatchEvent::NONE);
    EXPECT_EQ(watch.look(LIMIT, 0), LockWatchEvent::NONE);
    EXPECT_TRUE(watch.armed());
    EXPECT_EQ(watch.look(LIMIT, LIMIT), LockWatchEvent::NEAR_LIMIT);
    EXPECT_EQ(watch.look(0, LockWatch::UNLIMITED), LockWatchEvent::NONE);
    EXPECT_FALSE(watch.armed());
}

TEST(LockWatch, NothingLockedNeverWarns) {
    LockWatch watch;
    EXPECT_EQ(watch.look(0, LIMIT), LockWatchEvent::NONE);
    EXPECT_EQ(watch.look(0, 1), LockWatchEvent::NONE);
}

}  // namespace
}  // namespace scada::io
