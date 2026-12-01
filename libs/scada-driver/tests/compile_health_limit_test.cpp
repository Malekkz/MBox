// The compile's health rules against configuration schemas 0.13: at most
// 16 rules apply to one point (CF-617), and `applies_to` resolved as
// validation resolves it, with its shortcuts (D-204; #136): a pattern
// matched once per device, against the names with its literal prefix, none
// matched once the rule has every point, and none after the device's
// CF-617.

#include "compile_fixture.h"
#include "scada/conf/expand.h"
#include "scada/conf/name_pattern.h"
#include "scada/driver/compiled.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::one_device;

constexpr const char* HOLDING_U16 =
    "address: { table: holding, register: 1, type: uint16 }";
constexpr std::size_t LIMIT = conf::MAX_HEALTH_RULES_PER_POINT;
constexpr std::uint64_t NO_LIMIT = std::numeric_limits<std::uint64_t>::max();

std::string point(const std::string& name, const std::string& keys = {}) {
    return "          - { name: " + name + ", " + HOLDING_U16 +
           (keys.empty() ? "" : ", " + keys) + " }\n";
}

// Points `h` (the health point) and `names`.
std::string points_of(const std::vector<std::string>& names) {
    std::string text = point("h");
    for (const std::string& name : names) {
        text += point(name);
    }
    return text;
}

// A health rule of health point `h` applying to `applies_to`.
std::string rule(const std::string& applies_to) {
    return "          - { point: h, good_when: 1, applies_to: " + applies_to +
           " }\n";
}

std::string health(const std::vector<std::string>& rules) {
    std::string text = "        health:\n";
    for (const std::string& each : rules) {
        text += rule(each);
    }
    return text;
}

std::vector<std::string> repeated(const std::string& applies_to,
                                  std::size_t count) {
    return std::vector<std::string>(count, applies_to);
}

const CompiledPoint& point_named(const Compiled& compiled,
                                 std::string_view name,
                                 std::size_t device = 0) {
    const std::vector<CompiledPoint>& points =
        compiled.config.channels.at(0).devices.at(device).points;
    const auto found = std::ranges::find(points, name, &CompiledPoint::name);
    if (found == points.end()) {
        ADD_FAILURE() << "no point " << name;
        return points.front();
    }
    return *found;
}

bool refused_617(const Compiled& compiled, std::string_view point_name) {
    const std::string all = joined(compiled.errors);
    return !compiled.status.ok() && compiled.errors.size() == 1 &&
           all.find("CF-617") != std::string::npos &&
           all.find("point \"" + std::string(point_name) + "\"") !=
               std::string::npos;
}

// The work of matching `pattern` against `names` once, as validation
// counts it.
std::uint64_t one_pass(std::string_view pattern,
                       std::vector<std::string_view> names) {
    std::ranges::sort(names);
    std::uint64_t work = 0;
    static_cast<void>(conf::match_sorted_names(pattern, names, work, NO_LIMIT));
    return work;
}

// 16 rules on a point pass, `all`, names and patterns counted alike; the
// 17th is refused (CF-617) at its `applies_to`, naming the point.
TEST(CompileHealthLimit, SixteenRulesOnAPointAndTheSeventeenthIsRefused) {
    constexpr std::size_t ALL_RULES = 8;
    constexpr std::size_t EACH_FORM = 4;
    std::vector<std::string> rules = repeated("all", ALL_RULES);
    for (const std::string& each : repeated("[a1]", EACH_FORM)) {
        rules.push_back(each);
    }
    for (const std::string& each : repeated(R"(["a*"])", EACH_FORM)) {
        rules.push_back(each);
    }
    const std::string points = points_of({"a1", "a2", "b1"});
    const Compiled sixteen = compile_yaml(one_device(points, health(rules)));
    ASSERT_TRUE(sixteen.status.ok()) << joined(sixteen.errors);
    EXPECT_EQ(point_named(sixteen, "a1").rules.health.size(), LIMIT);
    EXPECT_EQ(point_named(sixteen, "b1").rules.health.size(), ALL_RULES);
    rules.emplace_back("[\"a?\"]");
    EXPECT_TRUE(
        refused_617(compile_yaml(one_device(points, health(rules))), "a1"));
}

// A point named many times by one rule (a name and patterns) counts once.
TEST(CompileHealthLimit, APointNamedManyTimesByOneRuleCountsOnce) {
    const Compiled compiled = compile_yaml(
        one_device(points_of({"a1", "a2"}),
                   health(repeated(R"([a1, a1, "a*", "a?", "a1*"])", LIMIT))));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(point_named(compiled, "a1").rules.health.size(), LIMIT);
    EXPECT_EQ(point_named(compiled, "a2").rules.health.size(), LIMIT);
}

// The refusal names the first point that goes over, not one that has
// exactly 16: `a1` at 16, `b1` at 17.
TEST(CompileHealthLimit, TheRefusalNamesThePointThatGoesOver) {
    std::vector<std::string> rules = repeated("[a1, b1]", LIMIT);
    rules.emplace_back("[b1]");
    EXPECT_TRUE(refused_617(
        compile_yaml(one_device(points_of({"a1", "b1"}), health(rules))),
        "b1"));
}

// Twenty `all` rules are one refusal, at the 17th, for the first point by
// name.
TEST(CompileHealthLimit, TwentyAllRulesAreOneRefusal) {
    constexpr std::size_t TWENTY = 20;
    EXPECT_TRUE(
        refused_617(compile_yaml(one_device(points_of({"b1", "a1"}),
                                            health(repeated("all", TWENTY)))),
                    "a1"));
}

// Every point the rule names counts, as validation counts it: a write-only
// point, and a health point, which the driver never places a rule on.
TEST(CompileHealthLimit, AWriteOnlyPointAndAHealthPointCount) {
    const std::string points =
        points_of({"a1"}) + point("w", "access: wo, storage: volatile");
    EXPECT_TRUE(refused_617(
        compile_yaml(one_device(points, health(repeated("[w]", LIMIT + 1)))),
        "w"));
    EXPECT_TRUE(refused_617(
        compile_yaml(one_device(points, health(repeated("[h]", LIMIT + 1)))),
        "h"));
}

// A pattern given many times in one rule is matched once (the memo): 2,000
// copies fit the work of one pass.
TEST(CompileHealthLimit, CopiesOfAPatternInARuleCostOnePass) {
    constexpr std::size_t COPIES = 2'000;
    std::string listed = "[";
    for (std::size_t copy = 0; copy < COPIES; ++copy) {
        listed += copy == 0 ? "\"a*\"" : ", \"a*\"";
    }
    listed += "]";
    const Compiled compiled = compile_yaml(
        one_device(points_of({"a1", "a2", "b1"}), health({listed})), nullptr,
        one_pass("a*", {"h", "a1", "a2", "b1"}));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

// Once a rule has every point, no pattern after it is matched: 2,000
// distinct patterns after `*` cost nothing (and, never matched, are not
// refused for matching nothing).
TEST(CompileHealthLimit, PatternsAfterEveryPointCostNothing) {
    constexpr std::size_t PATTERNS = 2'000;
    std::string listed = "[\"*\"";
    for (std::size_t number = 0; number < PATTERNS; ++number) {
        listed += ", \"x" + std::to_string(number) + "*\"";
    }
    listed += "]";
    const Compiled compiled =
        compile_yaml(one_device(points_of({"a1", "b1"}), health({listed})),
                     nullptr, one_pass("*", {"h", "a1", "b1"}));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
}

// A pattern is matched once per device: in 16 rules it costs one pass.
TEST(CompileHealthLimit, OnePatternInManyRulesCostsOnePass) {
    const Compiled compiled =
        compile_yaml(one_device(points_of({"a1", "a2", "b1"}),
                                health(repeated("[\"a*\"]", LIMIT))),
                     nullptr, one_pass("a*", {"h", "a1", "a2", "b1"}));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(point_named(compiled, "a2").rules.health.size(), LIMIT);
}

// Only the names with the pattern's literal prefix are compared: `a*` on
// a device of 3 `a` points and 200 others costs three names.
TEST(CompileHealthLimit, OnlyNamesWithThePrefixAreCompared) {
    constexpr int OTHERS = 200;
    std::vector<std::string> names{"a1", "a2", "a3"};
    for (int number = 0; number < OTHERS; ++number) {
        names.push_back("z" + std::to_string(number));
    }
    std::vector<std::string_view> views{"h"};
    views.insert(views.end(), names.begin(), names.end());
    const std::uint64_t work = one_pass("a*", views);
    EXPECT_LT(work, 4 * conf::RUN_TIME_NAME_WORK + 64);
    const Compiled compiled = compile_yaml(
        one_device(points_of(names), health({"[\"a*\"]"})), nullptr, work);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(point_named(compiled, "a3").rules.health.size(), 1U);
    EXPECT_TRUE(point_named(compiled, "z7").rules.health.empty());
}

// After the device's CF-617 nothing more is resolved: a pattern after it
// is not matched, even with no budget, so the refusal stays one.
TEST(CompileHealthLimit, NoPatternIsMatchedAfterTheRefusal) {
    std::vector<std::string> rules = repeated("all", LIMIT + 1);
    rules.emplace_back("[\"a*\"]");
    EXPECT_TRUE(refused_617(
        compile_yaml(one_device(points_of({"a1", "a2"}), health(rules)),
                     nullptr, 0),
        "a1"));
}

// The memo of matched patterns belongs to one device: the same pattern on
// a second device is matched against that device's points. (`p*` is place
// 1 of the first device, `h p1`; on the second, `a1 a2 h p9`, place 1 is
// `a2`, which a memo kept across devices would give the rule.)
TEST(CompileHealthLimit, ThePatternMemoBelongsToOneDevice) {
    std::string yaml = one_device(points_of({"p1"}), health({"[\"p*\"]"}));
    yaml +=
        "      - name: d2\n"
        "        unit_id: 2\n" +
        health({"[\"p*\"]"}) + "        points:\n" +
        points_of({"a1", "a2", "p9"});
    const Compiled compiled = compile_yaml(yaml);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(point_named(compiled, "p1").rules.health.size(), 1U);
    EXPECT_EQ(point_named(compiled, "p9", 1).rules.health.size(), 1U);
    EXPECT_TRUE(point_named(compiled, "a2", 1).rules.health.empty());
}

}  // namespace
}  // namespace scada::driver
