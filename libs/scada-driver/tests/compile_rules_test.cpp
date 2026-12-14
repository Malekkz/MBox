// The compile step's rules pass (configuration schemas 4.7, 5.3 to 5.5;
// D-185), on fixtures written as YAML.

#include "compile_fixture.h"
#include "sample_helpers.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/name_pattern.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/zone_table.h"
#include "scada/tag/types.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using test::compile_yaml;
using test::Compiled;
using test::joined;
using test::one_device;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the test data

// The rules of point `index` of the fixture's one device; a failure when
// the fixture does not compile.
const PointRules* rules_of(const Compiled& compiled, std::size_t index) {
    if (!compiled.status.ok()) {
        ADD_FAILURE() << compiled.status.message() << "\n"
                      << joined(compiled.errors);
        return nullptr;
    }
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    return index < device.points.size() ? &device.points[index].rules : nullptr;
}

constexpr const char* HOLDING_U16 =
    "address: { table: holding, register: 1, type: uint16 }";

std::string point(const std::string& name, const std::string& keys,
                  const std::string& address = HOLDING_U16) {
    return "          - { name: " + name + ", " + address +
           (keys.empty() ? "" : ", " + keys) + " }\n";
}

// --- The tag type of 4.7 -----------------------------------------------------

struct TypeCase {
    std::string name;
    std::string keys;
    std::string address;
    tag::TagType type;
};

TEST(CompileRules, TheDerivedTagType) {
    const std::vector<TypeCase> cases{
        {"no scale", "", HOLDING_U16, tag::TagType::INT64},
        {"integer gain", "scale: { gain: 10, offset: 0 }", HOLDING_U16,
         tag::TagType::INT64},
        {"decimal gain", "scale: { gain: 10.0 }", HOLDING_U16,
         tag::TagType::FLOAT64},
        {"divide_by 10", "scale: { divide_by: 10 }", HOLDING_U16,
         tag::TagType::FLOAT64},
        {"divide_by 1", "scale: { divide_by: 1 }", HOLDING_U16,
         tag::TagType::INT64},
        {"a float raw", "",
         "address: { table: holding, register: 1, type: float32 }",
         tag::TagType::FLOAT64},
        {"a uint64 raw", "",
         "address: { table: holding, register: 1, type: uint64 }",
         tag::TagType::UINT64},
        {"a coil", "", "address: { table: coil, register: 1 }",
         tag::TagType::BOOL},
        {"a register bit", "",
         "address: { table: holding, register: 1, bit: 3 }",
         tag::TagType::BOOL},
        {"a double point",
         "kind: double_point, states: { 0: 0, 1: 1, 2: 2, 3: 3 }", HOLDING_U16,
         tag::TagType::INT64},
        // A.2: `epoch` and `datetime` are converted to INT64 ns UTC.
        {"an epoch", "",
         "address: { table: holding, register: 1, type: epoch }",
         tag::TagType::INT64},
        {"value_type wins", "value_type: float64", HOLDING_U16,
         tag::TagType::FLOAT64},
    };
    for (const TypeCase& each : cases) {
        const Compiled compiled =
            compile_yaml(one_device(point("p", each.keys, each.address)));
        const PointRules* rules = rules_of(compiled, 0);
        ASSERT_NE(rules, nullptr) << each.name;
        EXPECT_EQ(rules->tag_type, each.type) << each.name;
    }
}

// --- scale, exponent_from, raw_range
// -------------------------------------------

TEST(CompileRules, AnIntegerScaling) {
    const Compiled compiled =
        compile_yaml(one_device(point("p", "scale: { gain: -3, offset: 7 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->scale.has_value()) {
        FAIL() << "rules->scale is not set";
    }
    const ScaleRule scale = *rules->scale;
    EXPECT_TRUE(scale.integer);
    EXPECT_EQ(scale.form, ScaleRule::Form::GAIN);
    // Both forms, the integer one and the binary64 one (ScaleRule).
    EXPECT_EQ((std::vector<double>{static_cast<double>(scale.gain_i),
                                   static_cast<double>(scale.offset_i),
                                   scale.gain, scale.offset}),
              (std::vector<double>{-3.0, 7.0, -3.0, 7.0}));
}

TEST(CompileRules, ADivideByScaling) {
    const Compiled compiled = compile_yaml(
        one_device(point("p", "scale: { divide_by: 10, offset: 0.5 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->scale.has_value()) {
        FAIL() << "rules->scale is not set";
    }
    EXPECT_FALSE(rules->scale->integer);
    EXPECT_EQ(rules->scale->form, ScaleRule::Form::DIVIDE_BY);
    EXPECT_EQ(rules->scale->divide_by, 10U);
    EXPECT_EQ(rules->scale->offset, 0.5);
}

TEST(CompileRules, AnExponentNamesACompanion) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "exponent_from: { point: e, direction: divide }") +
        point("e", "tag: false",
              "address: { table: holding, register: 2, type: int16 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->exponent.has_value()) {
        FAIL() << "rules->exponent is not set";
    }
    EXPECT_TRUE(rules->exponent->divide);
    ASSERT_EQ(rules->companions.size(), 1U);
    EXPECT_EQ(rules->companions[rules->exponent->companion], 1U);
    EXPECT_EQ(rules->tag_type, tag::TagType::FLOAT64);
}

TEST(CompileRules, ACompanionThatIsNoPointIsRefusedWhereItIsNamed) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "exponent_from: { point: nope, direction: multiply }")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("drivers/modbus/c1.yaml:9:"),
              std::string::npos)
        << compiled.errors[0];
    EXPECT_NE(compiled.errors[0].find("error CF-644"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("\"nope\""), std::string::npos);
}

TEST(CompileRules, ARawRange) {
    const Compiled compiled =
        compile_yaml(one_device(point("p", "raw_range: [0, 27648]")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->raw_range.has_value()) {
        FAIL() << "rules->raw_range is not set";
    }
    EXPECT_EQ(rules->raw_range->min, 0.0);
    EXPECT_EQ(rules->raw_range->max, 27648.0);
}

// --- quality_from, source_time_from
// -----------------------------------------------

TEST(CompileRules, QualityRulesWithAFieldAMapAndFlags) {
    const Compiled compiled = compile_yaml(one_device(
        point("p",
              "quality_from: [ { point: s, field: [0, 3], map: { 5: [bad, "
              "TEST], 0: good, default: uncertain } }, { point: self, bit: "
              "15, map: { 1: [uncertain, OUT_OF_RANGE] } } ]") +
        point("s", "tag: false",
              "address: { table: holding, register: 2, type: uint16 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->quality_rules.size(), 2U);
    const QualityRule& first = rules->quality_rules[0];
    EXPECT_FALSE(first.self);
    EXPECT_EQ(rules->companions.at(first.companion), 1U);
    EXPECT_TRUE(first.has_field);
    EXPECT_EQ(first.lo, 0U);
    EXPECT_EQ(first.hi, 3U);
    // Sorted by key, whatever the order written.
    ASSERT_EQ(first.entries.size(), 2U);
    EXPECT_EQ(first.entries[0].key, 0);
    EXPECT_EQ(first.entries[0].mark.quality, tag::Quality::GOOD);
    EXPECT_EQ(first.entries[1].key, 5);
    EXPECT_EQ(first.entries[1].mark.quality, tag::Quality::BAD);
    EXPECT_EQ(first.entries[1].mark.flags, tag::to_raw(tag::QualityFlag::TEST));
    EXPECT_EQ(first.otherwise.quality, tag::Quality::UNCERTAIN);
    const QualityRule& second = rules->quality_rules[1];
    EXPECT_TRUE(second.self);
    EXPECT_EQ(second.lo, 15U);
    EXPECT_EQ(second.hi, 15U);
    // No `default`: BAD (4.7).
    EXPECT_EQ(second.otherwise.quality, tag::Quality::BAD);
    EXPECT_TRUE(validate_point_rules(*rules).ok());
}

TEST(CompileRules, AFlagAConfigurationCannotGiveIsRefused) {
    const Compiled compiled = compile_yaml(one_device(point(
        "p",
        "quality_from: [ { point: self, map: { 1: [bad, COMM_FAIL] } } ]")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
}

TEST(CompileRules, ASourceTimeCompanion) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "source_time_from: t") +
        point("t", "tag: false",
              "address: { table: holding, register: 2, type: uint32 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->time_companion.has_value()) {
        FAIL() << "rules->time_companion is not set";
    }
    EXPECT_EQ(rules->companions.at(*rules->time_companion), 1U);
}

// --- invalid_values, on_invalid
// ------------------------------------------------

TEST(CompileRules, InvalidMarkersWithTheirActions) {
    const Compiled compiled = compile_yaml(one_device(point(
        "p",
        "on_invalid: keep_last, max_age: 10s, invalid_values: [ 0xFFFF, -1, "
        "{ raw: 0x8000, action: bad, flags: [OUT_OF_RANGE] }, { raw: 0x7FFF, "
        "action: { substitute: 42 } } ]",
        "address: { table: holding, register: 1, type: int16 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->markers.size(), 4U);
    // A bare pattern takes the point's `on_invalid`.
    EXPECT_EQ(rules->markers[0].pattern, 0xFFFFU);
    EXPECT_EQ(rules->markers[0].action, InvalidAction::KEEP_LAST);
    // -1 as its two's complement in 16 bits (2.3).
    EXPECT_EQ(rules->markers[1].pattern, 0xFFFFU);
    EXPECT_EQ(rules->markers[2].pattern, 0x8000U);
    EXPECT_EQ(rules->markers[2].action, InvalidAction::BAD);
    EXPECT_EQ(rules->markers[2].flags,
              tag::to_raw(tag::QualityFlag::OUT_OF_RANGE));
    EXPECT_EQ(rules->markers[3].action, InvalidAction::SUBSTITUTE);
    EXPECT_EQ(rules->markers[3].substitute.type, tag::TagType::INT64);
    EXPECT_EQ(rules->markers[3].substitute.i, 42);
}

TEST(CompileRules, NanIsAMarkerOfAFloatingRawTypeOnly) {
    const Compiled floating = compile_yaml(one_device(
        point("p", "invalid_values: [nan]",
              "address: { table: holding, register: 1, type: float32 }")));
    const PointRules* rules = rules_of(floating, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->markers.size(), 1U);
    EXPECT_TRUE(rules->markers[0].any_nan);
    const Compiled integer =
        compile_yaml(one_device(point("p", "invalid_values: [nan]")));
    EXPECT_FALSE(integer.status.ok());
}

TEST(CompileRules, APatternWiderThanTheRawTypeIsRefused) {
    const Compiled compiled =
        compile_yaml(one_device(point("p", "invalid_values: [0x10000]")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
}

// The map form that `defaults` give: the list of the point's own raw type.
TEST(CompileRules, InvalidValuesByRawType) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "invalid_values: { uint16: [0xFFFF], float32: [nan] }") +
        point("q", "invalid_values: { float32: [nan] }")));
    const PointRules* first = rules_of(compiled, 0);
    const PointRules* second = rules_of(compiled, 1);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(first->markers.size(), 1U);
    EXPECT_EQ(first->markers[0].pattern, 0xFFFFU);
    EXPECT_TRUE(second->markers.empty());
}

// --- counter, double_point, enum
// -----------------------------------------------

TEST(CompileRules, ACounterAsWritten) {
    const Compiled compiled = compile_yaml(
        one_device(point("c",
                         "kind: counter, counter: { limit: 9999, at_limit: "
                         "saturate, on_decrease: hold }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->counter.has_value()) {
        FAIL() << "no counter";
    }
    EXPECT_EQ(rules->counter->limit, 9999U);
    EXPECT_TRUE(rules->counter->saturate);
    EXPECT_EQ(rules->counter->on_decrease, CounterRule::OnDecrease::HOLD);
}

// The defaults of 5.3: the raw type's largest value, wrap, accept.
TEST(CompileRules, ACounterWithItsDefaults) {
    const Compiled compiled =
        compile_yaml(one_device(point("d", "kind: counter")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->counter.has_value()) {
        FAIL() << "no counter";
    }
    EXPECT_EQ(rules->counter->limit, 0xFFFFU);
    EXPECT_FALSE(rules->counter->saturate);
    EXPECT_EQ(rules->counter->on_decrease, CounterRule::OnDecrease::ACCEPT);
}

TEST(CompileRules, ADoublePointWithStates) {
    const Compiled compiled = compile_yaml(one_device(
        point("mapped", "kind: double_point, states: { 7: 3, 1: 2, 0: 1 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->double_point.has_value()) {
        FAIL() << "no double point";
    }
    // Sorted by raw code, whatever the order written.
    std::vector<std::int64_t> raws;
    std::vector<DoublePoint> codes;
    for (const DoublePointRule::Entry& entry : rules->double_point->states) {
        raws.push_back(entry.raw);
        codes.push_back(entry.code);
    }
    EXPECT_EQ(raws, (std::vector<std::int64_t>{0, 1, 7}));
    EXPECT_EQ(codes,
              (std::vector<DoublePoint>{DoublePoint::OPEN, DoublePoint::CLOSED,
                                        DoublePoint::BAD_STATE}));
    EXPECT_EQ(rules->tag_type, tag::TagType::INT64);
    EXPECT_TRUE(validate_point_rules(*rules).ok());
}

constexpr const char* TWO_BITS =
    "address: { on: { table: holding, register: 60, bit: 4 }, off: { table: "
    "holding, register: 60, bit: 5 } }";

// A.2: the bit shapes without `states` take the identity, raw code n to
// position n (off alone 1 open, on alone 2 closed).
TEST(CompileRules, ADoublePointOfTwoBitsWithoutStates) {
    const Compiled compiled =
        compile_yaml(one_device(point("bits", "kind: double_point", TWO_BITS)));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->double_point.has_value()) {
        FAIL() << "no double point";
    }
    std::vector<std::int64_t> raws;
    std::vector<DoublePoint> codes;
    for (const DoublePointRule::Entry& entry : rules->double_point->states) {
        raws.push_back(entry.raw);
        codes.push_back(entry.code);
    }
    EXPECT_EQ(raws, (std::vector<std::int64_t>{0, 1, 2, 3}));
    EXPECT_EQ(codes, (std::vector<DoublePoint>{
                         DoublePoint::INTERMEDIATE, DoublePoint::OPEN,
                         DoublePoint::CLOSED, DoublePoint::BAD_STATE}));
}

// CS 5.3, CF-613: a field or an integer needs `states`; the identity
// could show a closed breaker as open.
TEST(CompileRules, ADoublePointOfAFieldOrAnIntegerNeedsStates) {
    for (const char* address :
         {HOLDING_U16,
          "address: { table: holding, register: 61, type: uint16, field: [0, "
          "1] }"}) {
        const Compiled compiled =
            compile_yaml(one_device(point("p", "kind: double_point", address)));
        EXPECT_FALSE(compiled.status.ok()) << address;
        EXPECT_NE(joined(compiled.errors).find("CF-642"), std::string::npos)
            << address << "\n"
            << joined(compiled.errors);
    }
}

// A.2: three bits (`on`, `off`, `fault`) are a bit shape and take the
// identity; `parts` are an integer and need `states`.
TEST(CompileRules, TheStatesRuleByAddressShape) {
    const Compiled three_bits = compile_yaml(one_device(point(
        "p", "kind: double_point",
        "address: { on: { table: holding, register: 60, bit: 4 }, off: { "
        "table: holding, register: 60, bit: 5 }, fault: { table: holding, "
        "register: 60, bit: 6 } }")));
    const PointRules* rules = rules_of(three_bits, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->double_point.has_value()) {
        FAIL() << "no double point";
    }
    EXPECT_EQ(rules->double_point->states.size(), 4U);
    const Compiled parts = compile_yaml(one_device(point(
        "p", "kind: double_point",
        "address: { table: holding, parts: [ { register: 31 }, { register: "
        "30 } ], type: uint32 }")));
    EXPECT_FALSE(parts.status.ok());
    EXPECT_NE(joined(parts.errors).find("CF-642"), std::string::npos)
        << joined(parts.errors);
}

// A ring is refused at a point of the ring: A -> B -> C -> B at B, the
// fixture's line 10 (A on line 9), never at A, which is outside the ring.
TEST(CompileRules, ARingIsRefusedAtAPointOfTheRing) {
    const Compiled compiled = compile_yaml(one_device(
        point("a", "source_time_from: b") + point("b", "source_time_from: c") +
        point("c", "source_time_from: b")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("c1.yaml:10:"), std::string::npos)
        << compiled.errors[0];
    EXPECT_NE(compiled.errors[0].find("point b:"), std::string::npos)
        << compiled.errors[0];
    // The partner: C names B and closes the ring.
    EXPECT_NE(compiled.errors[0].find("with point c"), std::string::npos)
        << compiled.errors[0];
}

// Every ring of a device is reported, not only the first.
TEST(CompileRules, EachRingIsReported) {
    const Compiled compiled = compile_yaml(one_device(
        point("a", "source_time_from: b") + point("b", "source_time_from: a") +
        point("c", "") + point("d", "source_time_from: d")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 2U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("point a: its companions form a ring "
                                      "with point b"),
              std::string::npos)
        << compiled.errors[0];
    EXPECT_NE(compiled.errors[1].find("point d: its companions form a ring "
                                      "with point d"),
              std::string::npos)
        << compiled.errors[1];
}

// A `wo` double point is never read: it needs no `states` (as validation).
TEST(CompileRules, AWriteOnlyDoublePointNeedsNoStates) {
    const Compiled compiled = compile_yaml(one_device(point(
        "p", "kind: double_point, access: wo, storage: volatile",
        "address: { write: { on: { table: holding, register: 60, value: 1 }, "
        "off: { table: holding, register: 61, value: 1 } } }")));
    EXPECT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const Compiled integer = compile_yaml(one_device(
        point("q", "kind: double_point, access: wo, storage: volatile")));
    EXPECT_TRUE(integer.status.ok()) << joined(integer.errors);
}

// `1` and `0x1` are one code: refused at the second, never dropped.
TEST(CompileRules, ADoublePointStateGivenTwiceIsRefused) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "kind: double_point, states: { 1: 1, 0x1: 2, 0: 0 }")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
}

// --- Second-line refusals (the committee on #239, item 3)
// ---------------------------

struct Refusal {
    std::string what;
    std::string points;
};

TEST(CompileRules, WhatTheSchemasRefuseIsRefusedAgain) {
    const std::string other = point("q", "");
    const std::vector<Refusal> cases{
        {"at_limit", point("p", "kind: counter, counter: { at_limit: clamp }")},
        {"on_decrease",
         point("p", "kind: counter, counter: { on_decrease: ignore }")},
        {"direction",
         point("p", "exponent_from: { point: q, direction: up }") + other},
        {"on_invalid", point("p", "on_invalid: drop")},
        {"limit beyond the raw width",
         point("p", "kind: counter, counter: { limit: 65536 }")},
        {"gain and divide_by", point("p", "scale: { gain: 2, divide_by: 10 }")},
        {"divide_by 0", point("p", "scale: { divide_by: 0 }")},
        {"a reversed field",
         point("p",
               "quality_from: [ { point: q, field: [3, 1], map: { 0: bad "
               "} } ]") +
             other},
        {"a reversed raw_range", point("p", "raw_range: [10, 0]")},
        {"a point naming itself", point("p", "source_time_from: p")},
        {"a ring of companions",
         point("p", "source_time_from: q") + point("q", "source_time_from: p")},
    };
    for (const Refusal& each : cases) {
        const Compiled compiled = compile_yaml(one_device(each.points));
        EXPECT_FALSE(compiled.status.ok()) << each.what;
        EXPECT_NE(joined(compiled.errors).find("CF-641"), std::string::npos)
            << each.what << "\n"
            << joined(compiled.errors);
    }
}

// Point `p` with a `quality_from` rule on each of `companions` points
// `q0`, `q1`, ..., then those points, and `device_keys`.
std::string many_companions(std::size_t companions,
                            std::string_view device_keys = {}) {
    std::string points;
    std::string rules;
    for (std::size_t index = 0; index < companions; ++index) {
        const std::string name = "q" + std::to_string(index);
        // A coil, so that 65,536 of them stay within a file's 8 MiB.
        points += point(name, "", "address: { table: coil, register: 1 }");
        rules += (index == 0 ? "" : ", ") + std::string("{ point: ") + name +
                 ", bit: 0, map: { 1: bad } }";
    }
    return one_device(point("p", "quality_from: [ " + rules + " ]") + points,
                      device_keys);
}

// The contract bounds a point's companions only by its device's points
// (CS 1.3, 4.7; the review of PR 248): 300 `quality_from` companions and
// a health point after them are compiled, the health point at slot 300,
// past what a byte holds. Before, more than 255 were refused.
TEST(CompileRules, CompanionsPastAByteAreCompiled) {
    constexpr std::size_t QUALITY = 300;
    const Compiled compiled = compile_yaml(
        many_companions(
            QUALITY,
            "        health:\n"
            "          - { point: h, good_when: 1, applies_to: [p] }\n"
            "          - { point: q299, good_when: 1, applies_to: [p] "
            "}\n") +
        point("h", ""));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->companions.size(), QUALITY + 1);
    ASSERT_EQ(rules->quality_rules.size(), QUALITY);
    EXPECT_EQ(rules->quality_rules.back().companion, QUALITY - 1);
    const std::span<const HealthUse> uses = health_uses(rules->health);
    ASSERT_EQ(uses.size(), 2U);
    EXPECT_EQ(uses[0].companion(), QUALITY);
    EXPECT_EQ(rules->companions.at(uses[0].companion()), QUALITY + 1);
    // `q299`, already a companion, keeps its slot.
    EXPECT_EQ(uses[1].companion(), QUALITY - 1);
    EXPECT_TRUE(validate_point_rules(*rules).ok());
}

// A `quality_from` list over `q0` to `q{count - 1}`, backwards if asked.
std::string quality_over(std::size_t count, bool backwards) {
    std::string rules;
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t named = backwards ? count - 1 - index : index;
        rules += (index == 0 ? "" : ", ") + std::string("{ point: q") +
                 std::to_string(named) + ", bit: 0, map: { 1: bad } }";
    }
    return "quality_from: [ " + rules + " ]";
}

// The slot of point `place`'s one health use, and the device index of its
// companion there.
std::pair<CompanionSlot, std::uint32_t> health_slot(const Compiled& compiled,
                                                    std::size_t place) {
    const PointRules* rules = rules_of(compiled, place);
    if (rules == nullptr || health_uses(rules->health).size() != 1) {
        ADD_FAILURE() << "point " << place << " has not one health use";
        return {};
    }
    const CompanionSlot slot = health_uses(rules->health)[0].companion();
    return {slot, rules->companions.at(slot)};
}

// A companion of a quality rule that a health rule reuses keeps its slot,
// here 1, and at run time that companion's value marks the point, not
// slot 0's (the review of PR 248, mutant E11).
TEST(CompileRules, AHealthRuleReusesAQualityCompanionsSlot) {
    const Compiled compiled = compile_yaml(one_device(
        point("p",
              "quality_from: [ { point: s1, bit: 0, map: { 0: good, 1: "
              "good } }, { point: s2, bit: 0, map: { 0: good, 1: good "
              "} } ]") +
            point("s1", "") + point("s2", ""),
        "        health:\n"
        "          - { point: s2, good_when: 1, applies_to: [p] }\n"));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->companions, (std::vector<std::uint32_t>{1, 2}));
    const std::span<const HealthUse> uses = health_uses(rules->health);
    ASSERT_EQ(uses.size(), 1U);
    EXPECT_EQ(uses[0].companion(), 1U);
    // Raw values of s1 and s2, and the quality of p's value 5.
    const auto quality = [&](std::uint64_t first, std::uint64_t second) {
        constexpr unsigned WIDTH = 16;
        const std::array<CompanionInput, 2> companions{
            CompanionInput{.outcome = Outcome::VALUE,
                           .raw = raw_unsigned(first, WIDTH)},
            CompanionInput{.outcome = Outcome::VALUE,
                           .raw = raw_unsigned(second, WIDTH)}};
        std::array<char, TAG_STRING_MAX_BYTES> room{};
        PointState state = test::fresh_state(*rules, room);
        return test::processed(
                   *rules, state,
                   RawSample{.outcome = Outcome::VALUE,
                             .raw = raw_unsigned(5, WIDTH)},
                   companions,
                   SampleTimes{.receive_time_ns = 1, .receive_mono_ns = 1})
            .tag.quality;
    };
    EXPECT_EQ(quality(0, 1), tag::Quality::GOOD);
    EXPECT_EQ(quality(1, 0), tag::Quality::BAD);
}

// Two points of many companions each, in other orders: each point's
// slots are its own, not the first point's (the map of known_slot).
TEST(CompileRules, EachPointWithManyCompanionsHasItsOwnSlots) {
    constexpr std::size_t COMPANIONS = 40;
    std::string points;
    for (std::size_t index = 0; index < COMPANIONS; ++index) {
        points += point("q" + std::to_string(index), "",
                        "address: { table: coil, register: 1 }");
    }
    const Compiled compiled = compile_yaml(one_device(
        point("p1", quality_over(COMPANIONS, false)) +
            point("p2", quality_over(COMPANIONS, true)) + points,
        "        health:\n"
        "          - { point: q0, good_when: 1, applies_to: [p1, p2] }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    // `q0` is device point 2: slot 0 of p1, slot 39 of p2.
    EXPECT_EQ(health_slot(compiled, 0), std::pair(CompanionSlot{0}, 2U));
    EXPECT_EQ(health_slot(compiled, 1),
              std::pair(CompanionSlot{COMPANIONS - 1}, 2U));
}

// --- Survivors (item 4)
// ----------------------------------------------------------

// A signed raw type takes the `int` list of the map, never the `uint` one.
TEST(CompileRules, ASignedRawTypeTakesItsOwnList) {
    const Compiled compiled = compile_yaml(one_device(
        point("p", "invalid_values: { int16: [-1], uint16: [0x1234] }",
              "address: { table: holding, register: 1, type: int16 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->markers.size(), 1U);
    EXPECT_EQ(rules->markers[0].pattern, 0xFFFFU);
}

TEST(CompileRules, AFloatSubstitute) {
    const Compiled compiled = compile_yaml(one_device(
        point("p",
              "invalid_values: [ { raw: nan, action: { substitute: 1.5 } "
              "} ]",
              "address: { table: holding, register: 1, type: float32 }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->markers.size(), 1U);
    EXPECT_EQ(rules->markers[0].substitute.type, tag::TagType::FLOAT64);
    EXPECT_EQ(rules->markers[0].substitute.f, 1.5);
}

TEST(CompileRules, ACounterThatResets) {
    const Compiled compiled = compile_yaml(one_device(
        point("c", "kind: counter, counter: { on_decrease: reset }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->counter.has_value()) {
        FAIL() << "no counter";
    }
    EXPECT_EQ(rules->counter->on_decrease, CounterRule::OnDecrease::RESET);
}

// A.2: an `epoch` or `datetime` is a time once decoded; no key of the map
// form of `invalid_values` names it, so it takes none from the map.
TEST(CompileRules, ATimeTakesNoMarkerFromTheMap) {
    const Compiled compiled = compile_yaml(one_device(
        point("t", "invalid_values: { uint32: [0], int32: [0], time: [0] }",
              "address: { table: holding, register: 1, type: epoch }")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    EXPECT_TRUE(rules->markers.empty());
    EXPECT_EQ(rules->tag_type, tag::TagType::INT64);
}

TEST(CompileRules, AnInlineEnumerationAndOneOfTheDevice) {
    const Compiled compiled = compile_yaml(one_device(
        point("inline", "enum: { 3: fault, -1: unknown, 0: stopped }") +
            point("named", "enum: modes"),
        "        enums: { modes: { 0: off, 1: on } }\n"));
    const PointRules* inline_rules = rules_of(compiled, 0);
    const PointRules* named = rules_of(compiled, 1);
    ASSERT_NE(inline_rules, nullptr);
    ASSERT_NE(named, nullptr);
    EXPECT_TRUE(inline_rules->has_enum);
    EXPECT_EQ(inline_rules->enum_codes, (std::vector<std::int64_t>{-1, 0, 3}));
    EXPECT_EQ(inline_rules->tag_type, tag::TagType::INT64);
    EXPECT_EQ(named->enum_codes, (std::vector<std::int64_t>{0, 1}));
    EXPECT_TRUE(validate_point_rules(*inline_rules).ok());
}

// CS 13.3: the tables of `enums.yaml` the process's points name stand in
// the file's root `enums`; the device's own `enums` comes first.
TEST(CompileRules, AnEnumerationFromTheFilesEnumsAndTheDevicesFirst) {
    const Compiled compiled = compile_yaml(
        one_device(point("shared", "enum: modes") + point("own", "enum: own"),
                   "        enums: { own: { 5: five } }\n") +
        "enums:\n"
        "  modes: { 0: off, 7: on }\n"
        "  own: { 1: not_this_one }\n");
    const PointRules* shared = rules_of(compiled, 0);
    const PointRules* own = rules_of(compiled, 1);
    ASSERT_NE(shared, nullptr);
    ASSERT_NE(own, nullptr);
    EXPECT_EQ(shared->enum_codes, (std::vector<std::int64_t>{0, 7}));
    EXPECT_EQ(own->enum_codes, (std::vector<std::int64_t>{5}));
}

// A name in neither (the loader refuses it first; D-185, a second line).
TEST(CompileRules, AnEnumerationNotInTheFileIsRefused) {
    const Compiled compiled =
        compile_yaml(one_device(point("p", "enum: from_enums_yaml")) +
                     "enums:\n"
                     "  other: { 0: off }\n");
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-644"), std::string::npos);
}

// --- identify, restart_indication, health (4.8, 4.9)
// --------------------------

TEST(CompileRules, IdentityChecksOnAPointAndOnAnAddress) {
    const Compiled compiled = compile_yaml(one_device(
        point("model", "") + point("serial", ""),
        "        identify:\n"
        "          - { point: model, in: [7, 9] }\n"
        "          - { address: { table: input, register: 100, type: uint16 },"
        " range: [1, 5] }\n"
        "          - { point: serial, equals: 3 }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    // The address's point comes after the file's points, with no tag and in
    // no poll group (D-147).
    ASSERT_EQ(device.points.size(), 3U);
    EXPECT_EQ(device.points[2].name, "#identify.1");
    EXPECT_FALSE(device.points[2].rules.has_tag);
    EXPECT_FALSE(device.points[2].poll_group.has_value());
    ASSERT_NE(device.points[2].protocol, nullptr);
    ASSERT_EQ(device.identify.size(), 3U);
    EXPECT_EQ(device.identify[0].point, 0U);
    EXPECT_EQ(device.identify[0].kind, IdentityCheck::Kind::IN);
    EXPECT_EQ(device.identify[0].values.size(), 2U);
    EXPECT_EQ(device.identify[1].point, 2U);
    EXPECT_EQ(device.identify[1].kind, IdentityCheck::Kind::RANGE);
    EXPECT_EQ(device.identify[1].values.at(1).i, 5);
    EXPECT_EQ(device.identify[2].kind, IdentityCheck::Kind::EQUALS);
    EXPECT_EQ(device.identify[2].values.at(0).i, 3);
}

// Each address check reads its own point, in the order of the checks.
TEST(CompileRules, TwoAddressChecksReadTwoPoints) {
    const Compiled compiled = compile_yaml(one_device(
        point("model", ""),
        "        identify:\n"
        "          - { address: { table: input, register: 100, type: uint16 },"
        " equals: 1 }\n"
        "          - { address: { table: input, register: 101, type: uint16 },"
        " equals: 2 }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.points.size(), 3U);
    ASSERT_EQ(device.identify.size(), 2U);
    EXPECT_EQ(device.identify[0].point, 1U);
    EXPECT_EQ(device.identify[1].point, 2U);
    EXPECT_EQ(device.points[2].name, "#identify.1");
}

TEST(CompileRules, ARangeTheWrongWayRoundIsRefused) {
    const Compiled compiled = compile_yaml(
        one_device(point("model", ""),
                   "        identify: [ { point: model, range: [5, 1] } ]\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
}

TEST(CompileRules, RestartIndications) {
    const Compiled compiled = compile_yaml(
        one_device(point("uptime", "") + point("boot", "") + point("flag", ""),
                   "        restart_indication:\n"
                   "          - { point: uptime, rule: decreases }\n"
                   "          - { point: boot, rule: changes }\n"
                   "          - { point: flag, rule: { equals: 1 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.restart_indication.size(), 3U);
    EXPECT_EQ(device.restart_indication[0].kind, RestartRule::Kind::DECREASES);
    EXPECT_EQ(device.restart_indication[1].kind, RestartRule::Kind::CHANGES);
    EXPECT_EQ(device.restart_indication[1].point, 1U);
    EXPECT_EQ(device.restart_indication[2].kind, RestartRule::Kind::EQUALS);
    EXPECT_EQ(device.restart_indication[2].value.i, 1);
}

// A restart rule outside `decreases`, `changes` and `{ equals }` is
// refused, never read as `decreases`.
TEST(CompileRules, AnUnknownRestartRuleIsRefused) {
    for (const char* rule : {"falls", "{ above: 3 }"}) {
        const Compiled compiled = compile_yaml(
            one_device(point("uptime", ""),
                       std::string("        restart_indication:\n"
                                   "          - { point: uptime, rule: ") +
                           rule + " }\n"));
        EXPECT_FALSE(compiled.status.ok()) << rule;
        EXPECT_NE(joined(compiled.errors).find("CF-641"), std::string::npos)
            << rule << "\n"
            << joined(compiled.errors);
    }
}

// The health rule of the fixture below on one of its flow points.
void expect_status_health(const PointRules& rules) {
    ASSERT_EQ(health_uses(rules.health).size(), 1U);
    const HealthUse& use = health_uses(rules.health)[0];
    const HealthRule& rule = rules.health.table->rules.at(use.rule());
    EXPECT_EQ(rules.companions.at(use.companion()), 0U);
    EXPECT_TRUE(rule.has_field && rule.lo == 0 && rule.hi == 1);
    EXPECT_EQ(rule.good, (std::vector<std::int64_t>{0, 2}));
    EXPECT_TRUE(rule.comm_fail);
    EXPECT_TRUE(validate_point_rules(rules).ok());
}

TEST(CompileRules, AHealthRuleOnThePointsItAppliesTo) {
    const Compiled compiled = compile_yaml(one_device(
        point("status", "tag: false") + point("flow_a", "") +
            point("flow_b", "") + point("temp", ""),
        "        health:\n"
        "          - { point: status, good_when: { field: [0, 1], equals: [2,"
        " 0] }, applies_to: [\"flow_*\"], comm_fail: true }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    EXPECT_EQ(device.points[0].rules.health.count, 0U);
    EXPECT_EQ(device.points[3].rules.health.count, 0U);
    expect_status_health(device.points[1].rules);
    expect_status_health(device.points[2].rules);
}

// One copy of the rule, on the device, that both points name (the review
// of PR 248: no copy per point).
TEST(CompileRules, AHealthRuleIsHeldOnceByItsDevice) {
    const Compiled compiled = compile_yaml(one_device(
        point("status", "tag: false") + point("flow_a", "") +
            point("flow_b", ""),
        "        health:\n"
        "          - { point: status, good_when: 1, applies_to: all }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_NE(device.health, nullptr);
    EXPECT_EQ(device.health->rules.size(), 1U);
    EXPECT_EQ(device.health->uses.size(), 2U);
    EXPECT_EQ(device.points[1].rules.health.table, device.health.get());
    EXPECT_EQ(device.points[2].rules.health.table, device.health.get());
}

// --- device_time (4.6)
// --------------------------------------------------------

// Every zone is UTC, and only Europe/Berlin exists.
class OneZone final : public ZoneSource {
public:
    [[nodiscard]] Result<ZoneTable> zone(
        std::string_view name) const noexcept override {
        ++asked_;
        if (name != "Europe/Berlin") {
            return Status{StatusCode::NOT_FOUND, "no such zone"};
        }
        return ZoneTable{};
    }
    [[nodiscard]] int asked() const { return asked_; }

private:
    mutable int asked_ = 0;
};

TEST(CompileRules, ALocalDeviceTimeIsAZoneOwnedByTheConfiguration) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", "") + point("q", ""),
                   "        device_time: { zone: local, tz: Europe/Berlin, "
                   "trust: synced }\n"),
        &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    ASSERT_EQ(compiled.config.zones.size(), 1U);
    EXPECT_EQ(zones.asked(), 1);
    const PointRules* rules = rules_of(compiled, 1);
    ASSERT_NE(rules, nullptr);
    EXPECT_TRUE(rules->device_time.local);
    EXPECT_TRUE(rules->device_time.synced);
    EXPECT_EQ(rules->device_time.zone, compiled.config.zones[0].get());
}

// `zone` is `utc` or `local`, `trust` `unknown` or `synced`; another word
// is refused, never read as the default. `utc` needs no zone source.
TEST(CompileRules, DeviceTimeWordsOutsideTheirSetAreRefused) {
    const Compiled utc = compile_yaml(
        one_device(point("p", ""),
                   "        device_time: { zone: utc, trust: unknown }\n"));
    EXPECT_TRUE(utc.status.ok()) << joined(utc.errors);
    for (const char* keys : {"{ zone: gmt }", "{ zone: utc, trust: always }",
                             "{ zone: Local, tz: Europe/Berlin }"}) {
        const OneZone zones;
        const Compiled compiled = compile_yaml(
            one_device(point("p", ""),
                       std::string("        device_time: ") + keys + "\n"),
            &zones);
        EXPECT_FALSE(compiled.status.ok()) << keys;
        EXPECT_NE(joined(compiled.errors).find("CF-641"), std::string::npos)
            << keys << "\n"
            << joined(compiled.errors);
    }
}

// Two devices of one zone: the zone is asked for and kept once.
TEST(CompileRules, AZoneIsReadOnceForEveryDeviceOfIt) {
    const OneZone zones;
    std::string yaml =
        one_device(point("p", ""),
                   "        device_time: { zone: local, tz: Europe/Berlin }\n");
    yaml +=
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        device_time: { zone: local, tz: Europe/Berlin }\n"
        "        points:\n" +
        point("q", "");
    const Compiled compiled = compile_yaml(yaml, &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(zones.asked(), 1);
    ASSERT_EQ(compiled.config.zones.size(), 1U);
    const CompiledChannel& channel = compiled.config.channels.at(0);
    EXPECT_EQ(channel.devices.at(1).points.at(0).rules.device_time.zone,
              compiled.config.zones[0].get());
}

TEST(CompileRules, AnUnknownZoneIsRefusedAtItsName) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", ""),
                   "        device_time: { zone: local, tz: Mars/Olympus }\n"),
        &zones);
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("Mars/Olympus"), std::string::npos);
}

// The rules are checked as sample processing would check them: an integer
// value type with a scaling that is not of integers (CF-517) is refused at
// the point.
TEST(CompileRules, RulesProcessingCannotRunAreRefusedAtThePoint) {
    const Compiled compiled = compile_yaml(
        one_device(point("p", "value_type: int64, scale: { divide_by: 10 }")));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("point p"), std::string::npos);
}

// --- The committee's review of #242 ------------------------------------------

// Each point views its own uses of the device's rules, in the order of
// the rules, each with the slot of its own health point (the review of
// PR 248: one block of uses for the device, a view per point).
// The good value of the rule of a point's use `place`, and the device
// index of its health point.
std::pair<std::int64_t, std::uint32_t> use_of(const CompiledDevice& device,
                                              const PointRules& rules,
                                              std::size_t place) {
    const HealthUse use = health_uses(rules.health)[place];
    return {device.health->rules.at(use.rule()).good.at(0),
            rules.companions.at(use.companion())};
}

TEST(CompileRules, EachPointViewsItsOwnHealthUses) {
    const Compiled compiled = compile_yaml(one_device(
        point("h1", "") + point("h2", "") + point("a", "") + point("b", ""),
        "        health:\n"
        "          - { point: h1, good_when: 1, applies_to: [b] }\n"
        "          - { point: h2, good_when: 2, applies_to: [a] }\n"
        "          - { point: h1, good_when: 3, applies_to: all }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_NE(device.health, nullptr);
    ASSERT_EQ(device.health->rules.size(), 3U);
    EXPECT_EQ(device.health->uses.size(), 4U);
    const PointRules& on_a = device.points[2].rules;
    ASSERT_EQ(health_uses(on_a.health).size(), 2U);
    EXPECT_EQ(use_of(device, on_a, 0), std::pair(std::int64_t{2}, 1U));
    EXPECT_EQ(use_of(device, on_a, 1), std::pair(std::int64_t{3}, 0U));
    EXPECT_EQ(on_a.companions, (std::vector<std::uint32_t>{1, 0}));
    const PointRules& on_b = device.points[3].rules;
    ASSERT_EQ(health_uses(on_b.health).size(), 2U);
    EXPECT_EQ(use_of(device, on_b, 0), std::pair(std::int64_t{1}, 0U));
    EXPECT_EQ(use_of(device, on_b, 1), std::pair(std::int64_t{3}, 0U));
    // `b` takes h1 once, for both its rules.
    EXPECT_EQ(on_b.companions, std::vector<std::uint32_t>{0});
    EXPECT_TRUE(validate_point_rules(on_a).ok());
    EXPECT_TRUE(validate_point_rules(on_b).ok());
}

// A health rule never applies to a health point (the lead's ruling): with
// `all`, every point of the device but the health points takes the rule,
// so no health point is its own companion and no ring is refused.
TEST(CompileRules, AHealthRuleNeverAppliesToAHealthPoint) {
    const Compiled compiled = compile_yaml(one_device(
        point("gateway", "tag: false") + point("fault", "tag: false") +
            point("flow", ""),
        "        health:\n"
        "          - { point: gateway, good_when: 1, applies_to: all,"
        " comm_fail: true }\n"
        "          - { point: fault, good_when: [0], applies_to: all }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    EXPECT_EQ(device.points[0].rules.health.count, 0U);
    EXPECT_TRUE(device.points[0].rules.companions.empty());
    EXPECT_EQ(device.points[1].rules.health.count, 0U);
    EXPECT_TRUE(device.points[1].rules.companions.empty());
    const PointRules& flow = device.points[2].rules;
    const std::span<const HealthUse> uses = health_uses(flow.health);
    ASSERT_EQ(uses.size(), 2U);
    ASSERT_EQ(device.health->rules.size(), 2U);
    EXPECT_EQ(flow.companions.at(uses[0].companion()), 0U);
    EXPECT_TRUE(device.health->rules[uses[0].rule()].comm_fail);
    EXPECT_EQ(flow.companions.at(uses[1].companion()), 1U);
    EXPECT_FALSE(device.health->rules[uses[1].rule()].comm_fail);
}

// Listed by name or by pattern, a health point takes no health rule
// either.
TEST(CompileRules, AListedHealthPointTakesNoHealthRule) {
    const Compiled compiled = compile_yaml(one_device(
        point("st_a", "tag: false") + point("st_b", "") + point("st_c", ""),
        "        health:\n"
        "          - { point: st_a, good_when: 1, applies_to: [st_a, \"st_*\"] "
        "}\n"
        "          - { point: st_b, good_when: 1, applies_to: [st_a] }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    EXPECT_EQ(device.points[0].rules.health.count, 0U);
    EXPECT_EQ(device.points[1].rules.health.count, 0U);
    EXPECT_EQ(device.points[2].rules.health.count, 1U);
}

// `applies_to` is required (template.schema.json): a rule without it is
// refused, never read as `all`.
TEST(CompileRules, AHealthRuleWithoutAppliesToIsRefused) {
    const Compiled compiled = compile_yaml(
        one_device(point("status", "") + point("flow", ""),
                   "        health: [ { point: status, good_when: 1 } ]\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-642"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("applies_to"), std::string::npos);
}

// A name pattern's `*` stays within one segment (CS 2.5), as validation
// matches it: `inv*.power` takes `inv1.power`, not `inv1.dc.power`.
TEST(CompileRules, AppliesToTakesNamePatterns) {
    const Compiled compiled = compile_yaml(
        one_device(point("status", "") + point("inv1.power", "") +
                       point("inv1.dc.power", "") + point("inv22.power", ""),
                   "        health:\n"
                   "          - { point: status, good_when: 1, applies_to:"
                   " [\"inv*.power\"] }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    EXPECT_EQ(device.points[1].rules.health.count, 1U);
    EXPECT_EQ(device.points[2].rules.health.count, 0U);
    EXPECT_EQ(device.points[3].rules.health.count, 1U);
}

// A pattern that matches no point (CF-311 at validation) is refused again
// at the pattern.
TEST(CompileRules, APatternThatMatchesNoPointIsRefused) {
    const Compiled compiled = compile_yaml(
        one_device(point("status", "") + point("flow", ""),
                   "        health:\n"
                   "          - { point: status, good_when: 1, applies_to:"
                   " [flow, \"temp*\"] }\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-644"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("temp*"), std::string::npos);
}

// The patterns of one compile share validation's budget (D-120): 32 units
// a name compared and one a step of the matcher, checked before each
// comparison as validation checks it, and only the names with the
// pattern's literal prefix are compared (D-204). `f*` against `status`,
// `flow`, `fan` compares `fan` and `flow`: it fits a budget one unit above
// the work of comparing `fan`, and is CF-113 at exactly that work. Past
// it, CF-113 once, however many patterns follow. It is given as CF-641
// with CF-113's text, a code of the check's range (13.1; the review of
// PR 260).
TEST(CompileRules, HealthPatternsShareValidationsBudget) {
    std::uint64_t steps = 0;
    static_cast<void>(conf::matches_name_pattern("f*", "fan", steps));
    const std::uint64_t fan_work = conf::RUN_TIME_NAME_WORK + steps;
    const std::string yaml = one_device(
        point("status", "") + point("flow", "") + point("fan", ""),
        "        health:\n"
        "          - { point: status, good_when: 1, applies_to: [\"f*\"] }\n");
    const Compiled within = compile_yaml(yaml, nullptr, fan_work + 1);
    EXPECT_TRUE(within.status.ok()) << joined(within.errors);
    const Compiled past = compile_yaml(yaml, nullptr, fan_work);
    EXPECT_FALSE(past.status.ok());
    EXPECT_NE(joined(past.errors).find("CF-641: CF-113: the pattern matching"),
              std::string::npos)
        << joined(past.errors);
    const std::string two = one_device(
        point("status", "") + point("flow", "") + point("fan", ""),
        "        health:\n"
        "          - { point: status, good_when: 1, applies_to: [\"f*\"] }\n"
        "          - { point: status, good_when: 1, applies_to: [\"fa*\"] }\n");
    const Compiled refused = compile_yaml(two, nullptr, 1);
    EXPECT_FALSE(refused.status.ok());
    ASSERT_EQ(refused.errors.size(), 1U) << joined(refused.errors);
    EXPECT_NE(refused.errors[0].find("CF-641: CF-113: "), std::string::npos)
        << refused.errors[0];
}

// A pattern whose literal prefix no point's name has compares no name and
// spends none of the budget (D-204): with no budget left, it is still
// CF-644, as validation finds it.
TEST(CompileRules, TheNoMatchCheckSpendsNoBudget) {
    const Compiled compiled = compile_yaml(
        one_device(point("status", "") + point("flow", ""),
                   "        health:\n"
                   "          - { point: status, good_when: 1, applies_to:"
                   " [\"temp*\"] }\n"),
        nullptr, 0);
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-644"), std::string::npos);
}

// `identify`, `restart_indication` and `health` written as a map: refused,
// never read as an empty list (a device to be checked must not run
// unchecked).
TEST(CompileRules, ADeviceListInAnotherFormIsRefused) {
    for (const char* keys :
         {"        identify: { point: p, equals: 1 }\n",
          "        restart_indication: { point: p, rule: changes }\n",
          "        health: { point: p, good_when: 1, applies_to: all }\n"}) {
        const Compiled compiled =
            compile_yaml(one_device(point("p", "") + point("q", ""), keys));
        EXPECT_FALSE(compiled.status.ok()) << keys;
        ASSERT_EQ(compiled.errors.size(), 1U)
            << keys << joined(compiled.errors);
        EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
        EXPECT_NE(compiled.errors[0].find("is not a list"), std::string::npos);
    }
}

TEST(CompileRules, AGoodWhenThatIsNoIntegerIsRefused) {
    const Compiled compiled = compile_yaml(one_device(
        point("status", "") + point("flow", ""),
        "        health: [ { point: status, good_when: 1.5, applies_to: all } "
        "]\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("good_when"), std::string::npos);
}

TEST(CompileRules, AnIdentityPatternKeepsItsText) {
    const Compiled compiled = compile_yaml(one_device(
        point("model", "",
              "address: { table: holding, register: 1, type: string, length: "
              "8 }"),
        "        identify: [ { point: model, pattern: \"PM5?0*\" } ]\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.identify.size(), 1U);
    EXPECT_EQ(device.identify[0].kind, IdentityCheck::Kind::PATTERN);
    EXPECT_EQ(device.identify[0].pattern, "PM5?0*");
}

TEST(CompileRules, AnIdentityCheckWithNoPointOrAddressIsRefused) {
    const Compiled compiled = compile_yaml(one_device(
        point("model", ""), "        identify: [ { equals: 1 } ]\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-642"), std::string::npos);
}

// A restart rule its point cannot take (validate_restart_rule): `decreases`
// on a BOOL has no order a restart resets.
TEST(CompileRules, ARestartRuleItsPointCannotTakeIsRefused) {
    const Compiled compiled = compile_yaml(one_device(
        point("running", "", "address: { table: coil, register: 1 }"),
        "        restart_indication: [ { point: running, rule: decreases } "
        "]\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("decreases"), std::string::npos);
}

TEST(CompileRules, ALocalZoneWithoutTzIsRefused) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", ""), "        device_time: { zone: local }\n"),
        &zones);
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-642"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("tz"), std::string::npos);
    EXPECT_EQ(zones.asked(), 0);
}

// `device_time` in an address (CS 4.6, A.2) is merged key by key over the
// device's rule (CS, "How two values merge"; D-245): a `zone: local`
// address on a device of `{ zone: utc, trust: synced }` is local and keeps
// trust synced, while the device's other points keep the device's rule.
TEST(CompileRules, AnAddressDeviceTimeIsMergedOverTheDevicesRule) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", "",
                         "address: { table: holding, register: 1, type: "
                         "uint16, device_time: { zone: local, tz: "
                         "Europe/Berlin } }") +
                       point("q", "",
                             "address: { table: holding, register: 2, type: "
                             "uint16 }"),
                   "        device_time: { zone: utc, trust: synced }\n"),
        &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    ASSERT_EQ(compiled.config.zones.size(), 1U);
    const PointRules* own = rules_of(compiled, 0);
    const PointRules* other = rules_of(compiled, 1);
    ASSERT_NE(own, nullptr);
    ASSERT_NE(other, nullptr);
    EXPECT_TRUE(own->device_time.local);
    EXPECT_EQ(own->device_time.zone, compiled.config.zones[0].get());
    EXPECT_TRUE(own->device_time.synced);
    EXPECT_FALSE(other->device_time.local);
    EXPECT_TRUE(other->device_time.synced);
}

// An address that gives only `trust` keeps the device's local zone: a
// replacement would read it as UTC and shift every time it gives, with no
// error (the lead's ruling on PR 312). One that gives `zone: utc` is UTC.
TEST(CompileRules, AnAddressGivingOnlyTrustKeepsTheDevicesZone) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", "",
                         "address: { table: holding, register: 1, type: "
                         "uint16, device_time: { trust: synced } }") +
                       point("q", "",
                             "address: { table: holding, register: 2, type: "
                             "uint16, device_time: { zone: utc } }"),
                   "        device_time: { zone: local, tz: Europe/Berlin "
                   "}\n"),
        &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    ASSERT_EQ(compiled.config.zones.size(), 1U);
    const PointRules* trusted = rules_of(compiled, 0);
    const PointRules* utc = rules_of(compiled, 1);
    ASSERT_NE(trusted, nullptr);
    ASSERT_NE(utc, nullptr);
    EXPECT_TRUE(trusted->device_time.local);
    EXPECT_EQ(trusted->device_time.zone, compiled.config.zones[0].get());
    EXPECT_TRUE(trusted->device_time.synced);
    EXPECT_FALSE(utc->device_time.local);
    EXPECT_EQ(utc->device_time.zone, nullptr);
    EXPECT_FALSE(utc->device_time.synced);
}

// A `source_time_from` companion's time is read with the companion's own
// rule, its address's `device_time` included (D-245).
TEST(CompileRules, ACompanionTimeIsReadWithTheCompanionsOwnRule) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", "source_time_from: t") +
                       point("t", "tag: false",
                             "address: { table: holding, register: 2, type: "
                             "uint32, device_time: { zone: local, tz: "
                             "Europe/Berlin, trust: synced } }"),
                   ""),
        &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    EXPECT_FALSE(rules->device_time.local);
    EXPECT_TRUE(rules->companion_time.local);
    EXPECT_TRUE(rules->companion_time.synced);
    EXPECT_EQ(rules->companion_time.zone, compiled.config.zones.at(0).get());
}

// An address's `device_time` is checked as a device's, after the merge:
// `zone: local` with no zone from the address or the device is CF-642, and
// a word outside its set is refused (CF-641).
TEST(CompileRules, AnAddressDeviceTimeIsCheckedAsADevicesIs) {
    const OneZone zones;
    for (const auto& [keys, code] :
         {std::pair{"{ zone: local }", "CF-642"},
          std::pair{"{ zone: utc, trust: always }", "CF-641"},
          std::pair{"{ zone: local, tz: Mars/Olympus }", "CF-641"}}) {
        const Compiled compiled = compile_yaml(
            one_device(point("p", "",
                             std::string("address: { table: holding, register: "
                                         "1, type: uint16, device_time: ") +
                                 keys + " }"),
                       ""),
            &zones);
        EXPECT_FALSE(compiled.status.ok()) << keys;
        EXPECT_NE(joined(compiled.errors).find(code), std::string::npos)
            << keys << "\n"
            << joined(compiled.errors);
    }
}

// The point of an address check reads the device's time as the file's
// points do.
TEST(CompileRules, AnIdentityPointTakesTheDeviceTime) {
    const OneZone zones;
    const Compiled compiled = compile_yaml(
        one_device(point("p", ""),
                   "        device_time: { zone: local, tz: Europe/Berlin }\n"
                   "        identify:\n"
                   "          - { address: { table: input, register: 100, type:"
                   " uint16 }, equals: 1 }\n"),
        &zones);
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.points.size(), 2U);
    EXPECT_TRUE(device.points[1].rules.device_time.local);
    EXPECT_EQ(device.points[1].rules.device_time.zone,
              compiled.config.zones.at(0).get());
}

// A zone that cannot be read is asked for once and refused at each device
// that names it.
TEST(CompileRules, AnUnreadableZoneIsAskedForOnce) {
    const OneZone zones;
    std::string yaml =
        one_device(point("p", ""),
                   "        device_time: { zone: local, tz: Mars/Olympus }\n");
    yaml +=
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        device_time: { zone: local, tz: Mars/Olympus }\n"
        "        points:\n" +
        point("q", "");
    const Compiled compiled = compile_yaml(yaml, &zones);
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_EQ(zones.asked(), 1);
    ASSERT_EQ(compiled.errors.size(), 2U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[1].find("Mars/Olympus"), std::string::npos);
    EXPECT_NE(compiled.errors[1].find("no such zone"), std::string::npos);
}

// The point of an address check is named in a form no point name can
// take: a file point named `identify.0` is another point.
TEST(CompileRules, AnIdentityPointNameIsNoPointName) {
    const Compiled compiled = compile_yaml(one_device(
        point("identify.0", ""),
        "        identify:\n"
        "          - { address: { table: input, register: 100, type: uint16 },"
        " equals: 1 }\n"
        "        restart_indication: [ { point: identify.0, rule: changes } "
        "]\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.points.size(), 2U);
    EXPECT_EQ(device.points[1].name, "#identify.0");
    EXPECT_NE(device.points[0].name, device.points[1].name);
    ASSERT_EQ(device.restart_indication.size(), 1U);
    EXPECT_EQ(device.restart_indication[0].point, 0U);
}

// Plain point names in `applies_to` take the rule; the others do not.
TEST(CompileRules, AppliesToTakesPlainNames) {
    const Compiled compiled = compile_yaml(one_device(
        point("status", "") + point("flow", "") + point("temp", ""),
        "        health:\n"
        "          - { point: status, good_when: 1, applies_to: [flow] }\n"));
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    EXPECT_EQ(device.points[1].rules.health.count, 1U);
    EXPECT_EQ(device.points[2].rules.health.count, 0U);
}

// `applies_to` is `all` or a list (template.schema.json): a single name
// is refused, never read as a list of one.
TEST(CompileRules, AppliesToAsASingleNameIsRefused) {
    const Compiled compiled = compile_yaml(
        one_device(point("status", "") + point("flow", ""),
                   "        health:\n"
                   "          - { point: status, good_when: 1, applies_to:"
                   " flow }\n"));
    EXPECT_FALSE(compiled.status.ok());
    ASSERT_EQ(compiled.errors.size(), 1U) << joined(compiled.errors);
    EXPECT_NE(compiled.errors[0].find("CF-641"), std::string::npos);
    EXPECT_NE(compiled.errors[0].find("applies_to"), std::string::npos);
}

// The form that owns the file takes the zones of its settings.
TEST(CompileRules, AnOwnedFileTakesTheSettingsZones) {
    const OneZone zones;
    std::optional<conf::ExpandedConfig> parsed = test::expanded_of(one_device(
        point("p", ""),
        "        device_time: { zone: local, tz: Europe/Berlin }\n"));
    if (!parsed) {
        FAIL();
    }
    const test::TestProtocol protocol;
    CompiledConfig out;
    conf::Diagnostics errors;
    const Status status = compile_config(
        std::make_unique<conf::ExpandedConfig>(std::move(*parsed)),
        CompileSource{.zones = &zones}, protocol, out, errors);
    ASSERT_TRUE(status.ok()) << status.message();
    EXPECT_EQ(zones.asked(), 1);
    ASSERT_EQ(out.zones.size(), 1U);
    EXPECT_EQ(
        out.channels.at(0).devices.at(0).points.at(0).rules.device_time.zone,
        out.zones[0].get());
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
