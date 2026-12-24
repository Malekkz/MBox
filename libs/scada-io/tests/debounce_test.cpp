// The debounce of a digital input in the decode (driver interface contract
// 13.1; #524, D-350): a duration measured from the first sample at the new
// level, the first sample taken at once, a bounce back cancelling, the reset
// of a failed read, and durations below, equal to and above the scan period,
// including a live re-time while a change is pending. Times are given, as
// the scan's clock would give them; nothing sleeps.

#include "scada/io/debounce.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t NS_MS = 1'000'000;
constexpr std::int64_t START_NS =
    5'000 * NS_MS;  // any start on CLOCK_MONOTONIC

// Samples `raw` every `period_ns` from `from_ns` for `count` samples; the
// level after the last one.
bool sample_every(LineDebounce& line, bool raw, std::int64_t from_ns,
                  std::int64_t period_ns, int count) {
    bool level = false;
    for (int each = 0; each < count; ++each) {
        level = line.apply(raw, from_ns + each * period_ns);
    }
    return level;
}

TEST(LineDebounce, TheFirstSampleIsTakenAtOnce) {
    LineDebounce high(20 * NS_MS);
    EXPECT_TRUE(high.apply(true, START_NS));
    EXPECT_FALSE(high.pending());
    LineDebounce low(20 * NS_MS);
    EXPECT_FALSE(low.apply(false, START_NS));
}

TEST(LineDebounce, AChangeIsTakenAtItsDurationNotOneNanosecondBefore) {
    LineDebounce line(20 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(
        line.apply(true, START_NS + NS_MS));  // the first sample at high
    EXPECT_TRUE(line.pending());
    EXPECT_FALSE(line.apply(true, START_NS + NS_MS + 20 * NS_MS - 1));
    EXPECT_TRUE(line.apply(true, START_NS + NS_MS + 20 * NS_MS));
    EXPECT_FALSE(line.pending());
}

TEST(LineDebounce, OneSampleBackAtTheOldLevelCancelsTheChange) {
    LineDebounce line(20 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));
    EXPECT_FALSE(line.apply(false, START_NS + 20 * NS_MS));  // a bounce
    EXPECT_FALSE(line.pending());
    // High again: counted from here, not from the first high.
    EXPECT_FALSE(line.apply(true, START_NS + 30 * NS_MS));
    EXPECT_FALSE(line.apply(true, START_NS + 40 * NS_MS));
    EXPECT_FALSE(line.apply(true, START_NS + 49 * NS_MS));
    EXPECT_TRUE(line.apply(true, START_NS + 50 * NS_MS));
}

TEST(LineDebounce, AChangeBackIsDebouncedToo) {
    LineDebounce line(20 * NS_MS);
    ASSERT_TRUE(line.apply(true, START_NS));
    EXPECT_TRUE(line.apply(false, START_NS + 10 * NS_MS));
    EXPECT_TRUE(line.apply(false, START_NS + 29 * NS_MS));
    EXPECT_FALSE(line.apply(false, START_NS + 30 * NS_MS));
}

TEST(LineDebounce, ADurationOfZeroPassesEverySample) {
    LineDebounce line(0);
    EXPECT_FALSE(line.apply(false, START_NS));
    EXPECT_TRUE(line.apply(true, START_NS));
    EXPECT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.pending());
    LineDebounce below(-NS_MS);  // taken as 0
    EXPECT_EQ(below.period_ns(), 0);
    EXPECT_TRUE(below.apply(true, START_NS));
}

TEST(LineDebounce, AResetDropsThePendingChangeAndTakesTheNextSampleAtOnce) {
    LineDebounce line(20 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));
    line.reset();  // a failed read, or a close
    EXPECT_FALSE(line.pending());
    // Not debounced against the level before the failure (the committee's
    // Q4): the next good sample is the level at once.
    EXPECT_TRUE(line.apply(true, START_NS + 15 * NS_MS));
    line.reset();
    EXPECT_FALSE(line.apply(false, START_NS + 16 * NS_MS));
}

// Below, equal to and above the scan period: a steady change is seen at the
// first sample whose time is at least the duration after the first sample
// at the new level, so at most one scan period after the duration.
TEST(LineDebounce, ADurationBelowTheScanPeriodTakesOnePeriod) {
    LineDebounce line(3 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));
    EXPECT_TRUE(line.apply(true, START_NS + 20 * NS_MS));
}

TEST(LineDebounce, ADurationEqualToTheScanPeriodTakesOnePeriod) {
    LineDebounce line(10 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));
    EXPECT_TRUE(line.apply(true, START_NS + 20 * NS_MS));
}

TEST(LineDebounce, ADurationAboveTheScanPeriodTakesItsWholeDuration) {
    LineDebounce line(35 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));  // first high
    // 20, 30, 40 ms after it are not yet 35 ms... 40 is.
    EXPECT_FALSE(
        sample_every(line, true, START_NS + 20 * NS_MS, 10 * NS_MS, 3));
    EXPECT_TRUE(line.apply(true, START_NS + 50 * NS_MS));
}

// A live re-time while a change is pending (13.1: "a debounce is a
// duration, not a count of cycles"): the change is taken at the same time
// whatever the periods before and after.
TEST(LineDebounce, ALiveReTimeKeepsThePendingChangeOnItsTime) {
    // 10 ms to 100 ms: pending from START_NS + 10 ms, 250 ms debounce.
    LineDebounce faster(250 * NS_MS);
    ASSERT_FALSE(faster.apply(false, START_NS));
    EXPECT_FALSE(
        sample_every(faster, true, START_NS + 10 * NS_MS, 10 * NS_MS, 5));
    // The period becomes 100 ms after the sample at START_NS + 50 ms.
    EXPECT_FALSE(faster.apply(true, START_NS + 150 * NS_MS));
    EXPECT_FALSE(faster.apply(true, START_NS + 250 * NS_MS));
    EXPECT_TRUE(
        faster.apply(true, START_NS + 350 * NS_MS));  // >= START_NS + 260 ms

    // 100 ms to 10 ms: pending from START_NS + 100 ms, the same 250 ms.
    LineDebounce slower(250 * NS_MS);
    ASSERT_FALSE(slower.apply(false, START_NS));
    EXPECT_FALSE(slower.apply(true, START_NS + 100 * NS_MS));
    EXPECT_FALSE(slower.apply(true, START_NS + 200 * NS_MS));
    // The period becomes 10 ms: samples at 210, 220, ... ms.
    EXPECT_FALSE(
        sample_every(slower, true, START_NS + 210 * NS_MS, 10 * NS_MS, 14));
    EXPECT_FALSE(slower.apply(true, START_NS + 349 * NS_MS));
    EXPECT_TRUE(slower.apply(true, START_NS + 350 * NS_MS));
}

TEST(LineDebounce, ABounceFasterThanTheDurationNeverGetsThrough) {
    // A line toggling at every 10 ms sample for 1 s, with a 20 ms debounce:
    // the level stays as it was first.
    LineDebounce line(20 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    for (int each = 1; each <= 100; ++each) {
        EXPECT_FALSE(line.apply(each % 2 == 1,
                                START_NS + std::int64_t{each} * 10 * NS_MS));
    }
}

TEST(LineDebounce, ATimeBeforeThePendingStartIsNoTimePassed) {
    LineDebounce line(20 * NS_MS);
    ASSERT_FALSE(line.apply(false, START_NS));
    EXPECT_FALSE(line.apply(true, START_NS + 10 * NS_MS));
    EXPECT_FALSE(line.apply(true, START_NS));  // earlier: not taken as elapsed
    EXPECT_TRUE(line.apply(true, START_NS + 30 * NS_MS));
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
