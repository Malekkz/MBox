// The point limit (CF-414, contract 1.3; D-114) at 65,536 points through
// stages 1 to 4 and stage 5's tag, point, Modbus, channel, output and task
// rules; the rest left out (TestSkips, #342, D-267). With the two other
// limits_*_test.cpp parts it covers the whole chain at the limit in the
// ThreadSanitizer build, where limits_test.cpp would take most of its time
// limit.

#include "point_limit_parts.h"

#include <gtest/gtest.h>

namespace scada::conf {
namespace {

TEST(PointLimitInParts, StagesOneToFourAndTheStage5RulesAt65536Points) {
    const PointLimitRun run = run_point_limit(
        "1..32768",
        {.merged_points = true, .stage5_rules = false, .stages_6_and_7 = true});
    ASSERT_TRUE(run.validated);
    EXPECT_EQ(run.errors, 0U);
    EXPECT_EQ(run.points, 65536U);
    EXPECT_EQ(run.work.rule_points, 65536U);  // this part's stage ran
    EXPECT_EQ(run.work.merged_points, 0U);
    EXPECT_FALSE(run.tag_set);  // stages 6 and 7 left out
}

}  // namespace
}  // namespace scada::conf
