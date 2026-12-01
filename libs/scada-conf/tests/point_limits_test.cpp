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
#include <vector>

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

// meter_a with points `p0` to `p<points-1>` and `h`, all in `normal`,
// and the health rules given, one `applies_to` each.
std::string ruled(std::size_t points, const std::vector<std::string>& scopes) {
    std::string meter = "template: meter_a\nprotocol: modbus\npoints:\n";
    for (std::size_t i = 0; i < points; ++i) {
        meter +=
            "  - { name: p" + std::to_string(i) +
            ", address: { table: holding, register: " + std::to_string(i + 1) +
            ", type: uint16 } }\n";
    }
    meter +=
        "  - { name: h, address: { table: holding, register: 60001, type: "
        "uint16 } }\nhealth:\n";
    for (const std::string& scope : scopes) {
        meter += "  - { point: h, good_when: 0, applies_to: " + scope + " }\n";
    }
    return meter;
}

constexpr std::size_t RULE_LIMIT = 16;

// A pattern in many rules is matched once per device (D-204): 16 rules of
// one leading-wildcard pattern cost one pass, within a budget of about
// one.
TEST(PointLimits, APatternInManyRulesIsMatchedOnce) {
    ExpandLimits limits;
    limits.health_pattern_work = ONE_PASS_BUDGET;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml",
          ruled(SERVED_POINTS,
                std::vector<std::string>(RULE_LIMIT, "[ \"*7\" ]"))},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    EXPECT_EQ(expanded.error_count, 0U)
        << (expanded.lines.empty() ? std::string() : expanded.lines.front());
}

// No pattern is matched after the device's first CF-617, which refuses the
// tree anyway (D-204): 17 `all` rules, then a pattern that a budget of
// almost nothing could not match. Only CF-617, no CF-113.
TEST(PointLimits, NoPatternIsMatchedAfterTheFirstCf617) {
    std::vector<std::string> scopes(RULE_LIMIT + 1, "all");
    scopes.emplace_back("[ \"*7\" ]");
    ExpandLimits limits;
    limits.health_pattern_work = 1;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml", ruled(SERVED_POINTS, scopes)},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    ASSERT_EQ(expanded.lines.size(), 1U);
    EXPECT_NE(expanded.lines.front().find("error CF-617"), std::string::npos)
        << expanded.lines.front();
}

// A pattern is compared only with the names of its literal prefix
// (D-204): a thousand distinct one-point patterns `p1000*` to `p1999*`, one
// rule each, cost about a thousand names, within a budget of about one
// pass, where a full scan per pattern would cost a thousand passes.
TEST(PointLimits, APatternIsComparedOnlyWithItsPrefix) {
    constexpr std::size_t FIRST = 1000;
    std::vector<std::string> scopes;
    for (std::size_t i = FIRST; i < SERVED_POINTS; ++i) {
        scopes.push_back("[ \"p" + std::to_string(i) + "*\" ]");
    }
    ExpandLimits limits;
    limits.health_pattern_work = ONE_PASS_BUDGET;
    const Expanded expanded = expand_limited(
        {{"templates/meter_a.yaml", ruled(SERVED_POINTS, scopes)},
         {"drivers/modbus/line1.yaml", one_device()}},
        limits);
    EXPECT_EQ(expanded.error_count, 0U)
        << (expanded.lines.empty() ? std::string() : expanded.lines.front());
}

}  // namespace
}  // namespace scada::conf
