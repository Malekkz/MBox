// The point limit (CF-414, contract 1.3; D-114) through stages 1 to 4, 6
// and 7 at 65,536 points, stage 5's checkers left out (TestSkips, #342,
// D-267): the tag set and the expanded files of the limit. With the two
// other limits_*_test.cpp parts it covers the whole chain at the limit in
// the ThreadSanitizer build.

#include "point_limit_parts.h"

#include <gtest/gtest.h>

namespace scada::conf {
namespace {

TEST(PointLimitInParts, StagesSixAndSevenAt65536Points) {
    const PointLimitRun run = run_point_limit(
        "1..32768",
        {.merged_points = true, .stage5_rules = true, .stages_6_and_7 = false});
    ASSERT_TRUE(run.validated);
    EXPECT_EQ(run.errors, 0U);
    EXPECT_EQ(run.points, 65536U);
    EXPECT_TRUE(run.tag_set);
    EXPECT_GT(run.expanded_files, 0U);
    EXPECT_EQ(run.work.merged_points, 0U);
    EXPECT_EQ(run.work.rule_points, 0U);
}

}  // namespace
}  // namespace scada::conf
