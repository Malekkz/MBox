// The time of the health rules' patterns of stage 5 at the default budget
// (D-120; M4 of the review of #174): 20,000 points and 1,000 patterns that
// match none, about 5e10 matcher steps unbounded. A performance test, with
// release flags and its own time limit. Invented examples only.

#include "expand_cases.h"
#include "health_patterns_tree.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/validate.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <string>

namespace scada::conf {
namespace {

// The bound: the budget is worth about 0.75 s in release on x86-64 (D-120),
// the tree about 0.5 s without it; this leaves room for a slower runner.
constexpr double MAX_SECONDS = 10.0;
// The bound of the served tree: 0.40 s with the perf preset on x86-64, 3.6 s
// when served points were scanned for free (B-D1 of the delta check of
// #174); 0.43 to 0.58 s under full resolution, a repeated pattern skipped
// (D-204).
constexpr double MAX_SERVED_SECONDS = 2.0;

TEST(PointLimitsPerf, HealthPatternsAtTheDefaultBudget) {
    constexpr std::size_t POINTS = 20000;
    constexpr std::size_t RULES = 1000;
    const std::string meter = health_patterns_meter(POINTS, RULES);
    const auto start = std::chrono::steady_clock::now();
    const Result<Validation> validation =
        validated({{"templates/meter_a.yaml", meter},
                   {"drivers/modbus/line1.yaml", one_device()}});
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    ASSERT_TRUE(validation.ok());
    Lines errors;
    for (const Diagnostic& error : validation.value().report.errors) {
        errors.push_back(format(error));
    }
    // At one place, in the order of their codes: CF-113 once, at the first
    // pattern the budget does not match (the review of #179); the CF-612 of
    // the listed name, which is checked; CF-617 at the 17th rule, as every
    // rule matches `w` (D-204). The pattern after the budget is not
    // matched.
    ASSERT_EQ(errors.size(), 3U);
    EXPECT_TRUE(errors[0].starts_with(
        health_patterns_budget_error(MAX_HEALTH_PATTERN_WORK)))
        << errors[0];
    EXPECT_EQ(errors[1], health_patterns_zz_error(POINTS, RULES));
    EXPECT_TRUE(errors[2].starts_with(health_patterns_limit_error()))
        << errors[2];
    RecordProperty("seconds", std::to_string(seconds));
    EXPECT_LT(seconds, MAX_SECONDS);
}

// B-D1 of the delta check of #174, under full resolution (D-204): a rule
// of 20,000 copies of one pattern is matched once, not once a copy.
TEST(PointLimitsPerf, ServedPointsAreNotScannedForFree) {
    constexpr std::size_t POINTS = 20000;
    const std::string meter = served_patterns_meter(POINTS);
    const auto start = std::chrono::steady_clock::now();
    const Result<Validation> validation =
        validated({{"templates/meter_a.yaml", meter},
                   {"drivers/modbus/line1.yaml", one_device()}});
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    ASSERT_TRUE(validation.ok());
    EXPECT_EQ(validation.value().report.error_count, 0U);
    RecordProperty("seconds", std::to_string(seconds));
    EXPECT_LT(seconds, MAX_SERVED_SECONDS);
}

}  // namespace
}  // namespace scada::conf
