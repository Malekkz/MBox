// The time of the health rules' patterns of stage 5 at the default budget
// (D-120; M4 of the review of #174): 20,000 points and 1,000 patterns that
// match none, about 5e10 matcher steps unbounded. A performance test, with
// release flags and its own time limit. Invented examples only.

#include "expand_cases.h"
#include "health_patterns_tree.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/name_pattern.h"
#include "scada/conf/validate.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
    // CF-113 once, at the first pattern the budget does not match (the
    // review of #179); the listed name is checked; the pattern after the
    // budget is not.
    ASSERT_EQ(errors.size(), 2U);
    EXPECT_TRUE(errors.front().starts_with(
        health_patterns_budget_error(MAX_HEALTH_PATTERN_WORK)))
        << errors.front();
    EXPECT_EQ(errors.back(), health_patterns_zz_error(POINTS, RULES));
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

// The tree of the residual bound below: points `x00000z` to `x65533z` and
// `h`, and `rules` rules, rule i with the pattern `*<i, 5 digits>z`.
constexpr std::size_t RESIDUAL_POINTS = 65534;

std::string padded(std::size_t number) {
    constexpr std::size_t DIGITS = 5;
    const std::string text = std::to_string(number);
    return std::string(DIGITS - text.size(), '0') + text;
}

std::string residual_meter(std::size_t rules) {
    std::string text = "template: meter_a\nprotocol: modbus\npoints:\n";
    for (std::size_t i = 0; i < RESIDUAL_POINTS; ++i) {
        text +=
            "  - { name: x" + padded(i) +
            "z, address: { table: holding, register: " + std::to_string(i + 1) +
            ", type: uint16 } }\n";
    }
    text +=
        "  - { name: h, address: { table: holding, register: 65535, type: "
        "uint16 } }\nhealth:\n";
    for (std::size_t i = 0; i < rules; ++i) {
        text += "  - { point: h, good_when: 0, applies_to: [ \"*" + padded(i) +
                "z\" ] }\n";
    }
    return text;
}

// How many of its patterns fit the default budget, worked out with the
// matcher and the budget's counting: every name of every pattern compared
// while the work is still under the budget (D-204).
std::size_t residual_patterns_that_fit() {
    std::vector<std::string> names;
    for (std::size_t i = 0; i < RESIDUAL_POINTS; ++i) {
        names.push_back("x" + padded(i) + "z");
    }
    names.emplace_back("h");
    std::sort(names.begin(), names.end());
    std::uint64_t work = 0;
    for (std::size_t fitting = 0;; ++fitting) {
        const std::string pattern = "*" + padded(fitting) + "z";
        for (const std::string& name : names) {
            if (work >= MAX_HEALTH_PATTERN_WORK) {
                return fitting;
            }
            std::uint64_t steps = 0;
            static_cast<void>(matches_name_pattern(pattern, name, steps));
            work += RUN_TIME_NAME_WORK + steps;
        }
    }
}

// The one error of `validation`, formatted, or an empty string.
std::string only_error(const Result<Validation>& validation) {
    if (!validation.ok() || validation.value().report.errors.size() != 1) {
        return {};
    }
    return format(validation.value().report.errors.front());
}

// The residual case of 0.13 (the owner's choice A on #102, D-204): a tree
// that 0.12 accepted and 0.13 refuses with CF-113 only because its
// leading-wildcard patterns need more than the default budget. Every point
// is served, every pattern matches one point and has no literal prefix, so
// it is compared with every name. Validated with the patterns that fit
// (no error) and with one more (CF-113): just under and just over.
TEST(PointLimitsPerf, TheResidualBoundOfLeadingWildcards) {
    const std::size_t fitting = residual_patterns_that_fit();
    RecordProperty("patterns_that_fit", std::to_string(fitting));
    // The points pass the default tag limit of 50,000 (CF-1001).
    const std::string system =
        std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n";
    const auto start = std::chrono::steady_clock::now();
    const Result<Validation> under =
        validated({{"templates/meter_a.yaml", residual_meter(fitting)},
                   {"drivers/modbus/line1.yaml", one_device()},
                   {"system.yaml", system}});
    ASSERT_TRUE(under.ok());
    EXPECT_EQ(under.value().report.error_count, 0U);
    const Result<Validation> over =
        validated({{"templates/meter_a.yaml", residual_meter(fitting + 1)},
                   {"drivers/modbus/line1.yaml", one_device()},
                   {"system.yaml", system}});
    EXPECT_NE(only_error(over).find("error CF-113: the pattern matching of "
                                    "health rules exceeds its limit of "
                                    "1000000000 units"),
              std::string::npos)
        << only_error(over);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    RecordProperty("seconds", std::to_string(seconds));
    EXPECT_LT(seconds, 2 * MAX_SECONDS);
}

}  // namespace
}  // namespace scada::conf
