// The compile's bounds at the edges of what the contract allows (the
// review of PR 248): 65,536 health rules on a device, and its second lines
// past what validation writes, parsed as the expanded file's loader parses
// (no bound on the entries of one sequence). Trees of 65,536 entries, so a
// test program of its own, with each CompanionBounds case a CTest test of
// its own and one for the rest (#552, D-356): under the thread sanitizer on
// CI, the two companion cases took 42-62 s together and the rest 16-24 s.

#include "compile_fixture.h"
#include "scada/conf/expand.h"
#include "scada/conf/name_pattern.h"
#include "scada/driver/compiled.h"
#include "scada/driver/point_rules.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::one_device;

std::string point(const std::string& name, std::string_view address) {
    return "          - { name: " + name + ", " + std::string(address) + " }\n";
}

constexpr std::string_view COIL = "address: { table: coil, register: 1 }";
constexpr std::string_view HOLDING_U16 =
    "address: { table: holding, register: 1, type: uint16 }";

// Point `p` with a `quality_from` rule on each of `companions` coils `q0`,
// `q1`, ..., then those coils and `more` points, with `device_keys`:
// 65,536 of them stay within a file's 8 MiB.
std::string many_companions(std::size_t companions,
                            const std::string& more = {},
                            std::string_view device_keys = {}) {
    std::string points;
    std::string rules;
    for (std::size_t index = 0; index < companions; ++index) {
        const std::string name = "q" + std::to_string(index);
        points += point(name, COIL);
        rules += (index == 0 ? "" : ", ") + std::string("{ point: ") + name +
                 ", bit: 0, map: { 1: bad } }";
    }
    return one_device(point("p", std::string(HOLDING_U16) +
                                     ", quality_from: [ " + rules + " ]") +
                          points + more,
                      device_keys);
}

// 65,536 health rules, the most one sequence holds (CS 1.3), are
// compiled: 16 on each of 4,096 points, the last at place 65,535.
TEST(CompileBounds, AsManyHealthRulesAsASequenceHoldsAreCompiled) {
    constexpr std::size_t TARGETS =
        MAX_HEALTH_RULES_PER_DEVICE / conf::MAX_HEALTH_RULES_PER_POINT;
    std::string points = point("h", HOLDING_U16);
    for (std::size_t index = 0; index < TARGETS; ++index) {
        points += point("q" + std::to_string(index), COIL);
    }
    std::string health = "        health:\n";
    for (std::size_t rule = 0; rule < MAX_HEALTH_RULES_PER_DEVICE; ++rule) {
        health += "          - { point: h, good_when: 1, applies_to: [q" +
                  std::to_string(rule / conf::MAX_HEALTH_RULES_PER_POINT) +
                  "] }\n";
    }
    const Compiled compiled =
        compile_yaml(one_device(points, health), nullptr,
                     conf::MAX_HEALTH_PATTERN_WORK, test::loader_limits());
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_NE(device.health, nullptr);
    EXPECT_EQ(device.health->rules.size(), MAX_HEALTH_RULES_PER_DEVICE);
    const std::span<const HealthUse> last =
        health_uses(device.points.at(TARGETS).rules.health);
    ASSERT_EQ(last.size(), conf::MAX_HEALTH_RULES_PER_POINT);
    EXPECT_EQ(last.back().rule(), MAX_HEALTH_RULES_PER_DEVICE - 1);
}

// Past 65,535 companions a slot no longer fits: refused, which only a
// device of more than 65,536 points reaches, and validation refuses those
// (CF-414).
TEST(CompanionBounds, MoreCompanionsThanASlotHoldsAreRefused) {
    const Compiled compiled =
        compile_yaml(many_companions(MAX_COMPANIONS + 1), nullptr,
                     conf::MAX_HEALTH_PATTERN_WORK, test::loader_limits());
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(joined(compiled.errors).find("more than 65535 companions"),
              std::string::npos)
        << joined(compiled.errors);
}

// The same refusal on a health rule's path: 65,535 quality companions,
// then a health point that would be the 65,536th (mutant E03).
TEST(CompanionBounds, AHealthPointPastWhatASlotHoldsIsRefused) {
    const Compiled compiled = compile_yaml(
        many_companions(MAX_COMPANIONS, point("h", HOLDING_U16),
                        "        health:\n"
                        "          - { point: h, good_when: 1, applies_to: "
                        "[p] }\n"),
        nullptr, conf::MAX_HEALTH_PATTERN_WORK, test::loader_limits());
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(joined(compiled.errors).find("more than 65535 companions"),
              std::string::npos)
        << joined(compiled.errors);
    EXPECT_EQ(compiled.errors.size(), 1U);
}

// A device's place for a rule is 16 bits: past 65,536 rules, which
// validation never writes (CS 1.3: one sequence), the device is refused
// before any rule is resolved.
TEST(CompileBounds, MoreHealthRulesThanADeviceHoldsAreRefused) {
    std::string health = "        health:\n";
    for (std::size_t rule = 0; rule <= MAX_HEALTH_RULES_PER_DEVICE; ++rule) {
        health += "          - { point: h, good_when: 1, applies_to: [p] }\n";
    }
    const Compiled compiled = compile_yaml(
        one_device(point("h", HOLDING_U16) + point("p", HOLDING_U16), health),
        nullptr, conf::MAX_HEALTH_PATTERN_WORK, test::loader_limits());
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(joined(compiled.errors).find("more than 65536 health rules"),
              std::string::npos)
        << joined(compiled.errors);
    EXPECT_EQ(compiled.errors.size(), 1U);
}

}  // namespace
}  // namespace scada::driver
