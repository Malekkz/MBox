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
        {"a double point", "kind: double_point", HOLDING_U16,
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

// Without `states` the device gives the four codes itself (5.3).
TEST(CompileRules, ADoublePointWithoutStates) {
    const Compiled compiled =
        compile_yaml(one_device(point("bits", "kind: double_point")));
    const PointRules* rules = rules_of(compiled, 0);
    ASSERT_NE(rules, nullptr);
    if (!rules->double_point.has_value()) {
        FAIL() << "no double point";
    }
    EXPECT_EQ(rules->double_point->states.size(), 4U);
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
