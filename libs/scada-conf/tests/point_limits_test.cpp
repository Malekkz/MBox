// The budget of the health rules' patterns of stage 5 (D-120; M4 of the
// review of #174): a pattern the budget runs out in, and those after it,
// are not checked; a listed name is. A small budget here, so that it runs
// quickly under the sanitizers; `point_limits_perf_test.cpp` times the tree
// at the default budget. An executable of its own with its own time limit.
// Invented examples only.

#include "expand_cases.h"
#include "health_patterns_tree.h"
#include "scada/conf/expand.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace scada::conf {
namespace {

constexpr std::size_t POINTS = 2000;
constexpr std::size_t RULES = 100;

// About 5.3e6 units a pattern of the tree: room for 10 patterns.
constexpr std::uint64_t SMALL_BUDGET = 50'000'000;

TEST(PointLimits, HealthPatternsStopAtTheirBudget) {
    ExpandLimits limits;
    limits.health_pattern_work = SMALL_BUDGET;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml", health_patterns_meter(POINTS, RULES)},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    // CF-113 once, at the first pattern the budget does not check (the
    // review of #179); the listed name is checked; the pattern after the
    // budget is not.
    ASSERT_EQ(expanded.lines.size(), 2U);
    EXPECT_TRUE(expanded.lines.front().starts_with(
        health_patterns_budget_error(SMALL_BUDGET)));
    EXPECT_EQ(expanded.lines.back(), health_patterns_zz_error(POINTS, RULES));
}

// With room for every pattern, the last one is checked too.
TEST(PointLimits, HealthPatternsWithinTheirBudget) {
    constexpr std::size_t FEW = 5;
    ExpandLimits limits;
    limits.health_pattern_work = SMALL_BUDGET;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml", health_patterns_meter(POINTS, FEW)},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    ASSERT_EQ(expanded.lines.size(), 2U);
    EXPECT_EQ(expanded.lines.front(), health_patterns_zz_error(POINTS, FEW));
    EXPECT_NE(expanded.lines.back().find("point \"zz\""), std::string::npos);
}

// Room for about one pass over the 2,001 names of the served tree below
// (32 units a name and a few steps), not for two.
constexpr std::uint64_t ONE_PASS_BUDGET = 100'000;
constexpr std::size_t SERVED_POINTS = 2000;

// A pattern given many times in one rule is matched once (D-204): 2,000
// `p*` cost one pass.
TEST(PointLimits, ARepeatedPatternIsMatchedOnce) {
    ExpandLimits limits;
    limits.health_pattern_work = ONE_PASS_BUDGET;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml", served_patterns_meter(SERVED_POINTS)},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    EXPECT_EQ(expanded.error_count, 0U);
}

// No pattern is matched once the rule has every point (D-204): `*` takes
// them all, and the 2,000 patterns after it cost nothing.
TEST(PointLimits, NoPatternIsMatchedOnceTheRuleHasEveryPoint) {
    std::string meter = served_patterns_meter(SERVED_POINTS);
    // The rule's list: `*` first, then 2,000 other patterns.
    const std::string list = "    applies_to:\n";
    std::string patterns = list + "      - \"*\"\n";
    for (std::size_t i = 0; i < SERVED_POINTS; ++i) {
        patterns += "      - \"p" + std::to_string(i) + "*\"\n";
    }
    meter = meter.substr(0, meter.find(list)) + patterns;
    ExpandLimits limits;
    limits.health_pattern_work = ONE_PASS_BUDGET;
    const Expanded expanded =
        expand_limited({{"templates/meter_a.yaml", meter},
                        {"drivers/modbus/line1.yaml", one_device()}},
                       limits);
    EXPECT_EQ(expanded.error_count, 0U);
    // Without the shortcut the second pattern would pass the budget.
    limits.health_pattern_work = ONE_PASS_BUDGET / 2;
    EXPECT_EQ(expand_limited({{"templates/meter_a.yaml", meter},
                              {"drivers/modbus/line1.yaml", one_device()}},
                             limits)
                  .error_count,
              1U);
}

}  // namespace
}  // namespace scada::conf
