// The compile step's rules pass (configuration schemas 4.7, 5.3 to 5.5;
// D-185), on fixtures written as YAML.

#include "compile_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/point_rules.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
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

// More than 255 companions (a companion's slot is a byte).
TEST(CompileRules, MoreThan255CompanionsAreRefused) {
    std::string points;
    std::string rules;
    for (int index = 0; index < 256; ++index) {
        const std::string name = "q" + std::to_string(index);
        points += point(name, "");
        rules += (index == 0 ? "" : ", ") + std::string("{ point: ") + name +
                 ", bit: 0, map: { 1: bad } }";
    }
    const Compiled compiled = compile_yaml(
        one_device(point("p", "quality_from: [ " + rules + " ]") + points));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(joined(compiled.errors).find("more than 255 companions"),
              std::string::npos)
        << joined(compiled.errors);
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

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
