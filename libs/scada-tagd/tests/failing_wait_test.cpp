// The episode of a start's wait that keeps failing (decision D-321): when
// its WARNING is due, its fields, and its NOTICE only after a WARNING.

#include "failing_wait.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using scada::tagd::detail::FAILING_WARNING_PERIOD_NS;
using scada::tagd::detail::FailingFields;
using scada::tagd::detail::FailingWait;

constexpr std::int64_t PERIOD = 1'000;
constexpr std::int64_t FIRST_WALL_US = 123'456;
constexpr std::int64_t LATER_WALL_US = 999'999;

TEST(FailingWait, NoWarningBeforeAPeriodHasPassed) {
    FailingWait wait(PERIOD);
    EXPECT_FALSE(wait.failed("a", 0, FIRST_WALL_US).has_value());
    EXPECT_TRUE(wait.failing());
    EXPECT_FALSE(wait.failed("a", PERIOD - 1, LATER_WALL_US).has_value());
}

TEST(FailingWait, TheWarningCarriesTheLatestReasonTheCountAndTheFirstTime) {
    FailingWait wait(PERIOD);
    static_cast<void>(wait.failed("first", 0, FIRST_WALL_US));
    static_cast<void>(wait.failed("second", PERIOD / 2, LATER_WALL_US));
    // A missing record reads as a count of 0.
    const FailingFields due =
        wait.failed("third", PERIOD, LATER_WALL_US).value_or(FailingFields{});
    EXPECT_EQ(due.reason, "third");
    EXPECT_EQ(due.count, 3U);
    EXPECT_EQ(due.first_time_us, FIRST_WALL_US);
}

TEST(FailingWait, TheNextWarningIsAPeriodAfterTheLastOneLogged) {
    FailingWait wait(PERIOD);
    static_cast<void>(wait.failed("a", 0, FIRST_WALL_US));
    // A long pause: one WARNING, not one per period missed.
    constexpr std::int64_t LATE = 10 * PERIOD;
    EXPECT_TRUE(wait.failed("a", LATE, LATER_WALL_US).has_value());
    EXPECT_FALSE(wait.failed("a", LATE + 1, LATER_WALL_US).has_value());
    EXPECT_FALSE(
        wait.failed("a", LATE + PERIOD - 1, LATER_WALL_US).has_value());
    EXPECT_TRUE(wait.failed("a", LATE + PERIOD, LATER_WALL_US).has_value());
}

TEST(FailingWait, AnEndWithoutAWarningGivesNoNotice) {
    FailingWait wait(PERIOD);
    EXPECT_FALSE(wait.ended().has_value());
    static_cast<void>(wait.failed("a", 0, FIRST_WALL_US));
    EXPECT_FALSE(wait.ended().has_value());
    EXPECT_FALSE(wait.failing());
}

TEST(FailingWait, AnEndAfterAWarningGivesTheNoticeAndANewEpisodeStartsAfresh) {
    FailingWait wait(PERIOD);
    static_cast<void>(wait.failed("a", 0, FIRST_WALL_US));
    static_cast<void>(wait.failed("b", PERIOD, LATER_WALL_US));
    const FailingFields notice = wait.ended().value_or(FailingFields{});
    EXPECT_EQ(notice.count, 2U);
    EXPECT_EQ(notice.first_time_us, FIRST_WALL_US);
    EXPECT_FALSE(wait.ended().has_value());
    // The next episode counts from 1 and from its own first failure.
    constexpr std::int64_t AGAIN = 5 * PERIOD;
    EXPECT_FALSE(wait.failed("c", AGAIN, LATER_WALL_US).has_value());
    const FailingFields due = wait.failed("c", AGAIN + PERIOD, LATER_WALL_US)
                                  .value_or(FailingFields{});
    EXPECT_EQ(due.count, 2U);
    EXPECT_EQ(due.first_time_us, LATER_WALL_US);
}

TEST(FailingWait, NoPeriodTakesTenMinutes) {
    FailingWait wait(0);
    static_cast<void>(wait.failed("a", 0, FIRST_WALL_US));
    EXPECT_FALSE(wait.failed("a", FAILING_WARNING_PERIOD_NS - 1, FIRST_WALL_US)
                     .has_value());
    EXPECT_TRUE(
        wait.failed("a", FAILING_WARNING_PERIOD_NS, FIRST_WALL_US).has_value());
}

}  // namespace
