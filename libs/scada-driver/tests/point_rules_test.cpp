// validate_point_rules: what the compile step refuses, so that the
// processing never meets it (decision D-131, D-133).

#include "scada/driver/point_rules.h"

#include "scada/common/status.h"
#include "scada/driver/raw_value.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace scada::driver {
namespace {

using tag::TagType;

constexpr std::int64_t GAIN = 3;
constexpr std::int64_t OFFSET = -7;
constexpr std::uint8_t MISSING_SLOT = 9;
constexpr std::uint64_t DIVIDE_BY_10 = 10;
constexpr double HALF = 0.5;

// A field rule used on companion slot 1, then on slot 0 with an unsorted
// `good_when`, then a rule the table does not hold, then on MISSING_SLOT.
const HealthTable& health() {
    static const HealthTable TABLE{
        .rules = {HealthRule{
                      .has_field = true, .lo = 0, .hi = 1, .good = {1, 2}},
                  HealthRule{.good = {2, 1}}},
        .uses = {HealthUse(0, 1), HealthUse(1, 0), HealthUse(2, 0),
                 HealthUse(0, MISSING_SLOT)}};
    return TABLE;
}
constexpr std::uint32_t UNSORTED_USE = 1;
constexpr std::uint32_t NO_RULE_USE = 2;
constexpr std::uint32_t NO_SLOT_USE = 3;
constexpr std::uint8_t ALL_USES = 4;

PointRules valid() {
    PointRules rules;
    rules.tag_type = TagType::FLOAT64;
    rules.companions = {1, 2};
    rules.exponent = ExponentRule{.companion = 0};
    rules.quality_rules.push_back(QualityRule{
        .companion = 1,
        .has_field = true,
        .lo = 0,
        .hi = 3,
        .entries = {{.key = 0, .mark = {}}, {.key = 1, .mark = {}}}});
    rules.bits = {BitRule{.bit = 0}, BitRule{.bit = MAX_BIT_NUMBER}};
    rules.health = PointHealth{.table = &health(), .first = 0, .count = 1};
    return rules;
}

TEST(PointRules, ValidRulesPass) {
    EXPECT_TRUE(validate_point_rules(valid()).ok());
    PointRules integer;
    integer.tag_type = TagType::INT64;
    integer.scale =
        ScaleRule{.integer = true, .gain_i = GAIN, .offset_i = OFFSET};
    EXPECT_TRUE(validate_point_rules(integer).ok());
    integer.scale = ScaleRule{
        .form = ScaleRule::Form::DIVIDE_BY, .integer = true, .divide_by = 1};
    EXPECT_TRUE(validate_point_rules(integer).ok());
}

TEST(PointRules, FloatingRawTypeOnAnIntegerValueTypeIsRefused) {
    // CF-504 (decision D-134): an enumeration and a double point read a
    // floating raw value as a code (CS 5.3, 5.5); any other INT64 or UINT64
    // point is refused, a counter included. FLOAT64 takes any raw type.
    for (const TagType type : {TagType::INT64, TagType::UINT64}) {
        PointRules plain;
        plain.tag_type = type;
        plain.raw_kind = RawKind::FLOAT;
        EXPECT_EQ(validate_point_rules(plain).code(),
                  StatusCode::INVALID_ARGUMENT);
        PointRules counter = plain;
        counter.counter = CounterRule{};
        EXPECT_FALSE(validate_point_rules(counter).ok());
    }
    PointRules enumeration;
    enumeration.tag_type = TagType::INT64;
    enumeration.raw_kind = RawKind::FLOAT;
    enumeration.has_enum = true;
    enumeration.enum_codes = {0, 1};
    EXPECT_TRUE(validate_point_rules(enumeration).ok());
    PointRules double_point;
    double_point.tag_type = TagType::INT64;
    double_point.raw_kind = RawKind::FLOAT;
    double_point.double_point = DoublePointRule{};
    EXPECT_TRUE(validate_point_rules(double_point).ok());
    PointRules floating;
    floating.tag_type = TagType::FLOAT64;
    floating.raw_kind = RawKind::FLOAT;
    EXPECT_TRUE(validate_point_rules(floating).ok());
}

// #136 c21.9 (D-396): without a scale, an integer tag holds every raw
// value of its point (P1, P2), and a device time is INT64 (P5). With a scale
// the range is stage 5's and the run time's (OVERFLOW), not this check's.
TEST(PointRules, AnIntegerTagHoldsItsRawRange) {
    constexpr std::uint8_t WIDTH_16 = 16;
    const auto status = [](TagType type, RawKind kind, std::uint8_t width) {
        PointRules rules;
        rules.tag_type = type;
        rules.raw_kind = kind;
        rules.raw_width = width;
        return validate_point_rules(rules);
    };
    // P1: a signed raw, any width, in a UINT64 tag.
    EXPECT_EQ(status(TagType::UINT64, RawKind::SIGNED, WIDTH_16).code(),
              StatusCode::INVALID_ARGUMENT);
    // P2: a 64-bit unsigned raw in an INT64 tag; a narrower one fits.
    EXPECT_EQ(status(TagType::INT64, RawKind::UNSIGNED, RAW_MAX_WIDTH).code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(status(TagType::INT64, RawKind::UNSIGNED, WIDTH_16).ok());
    // P5: a device time in a tag of another type than INT64.
    for (const TagType type : {TagType::UINT64, TagType::FLOAT64}) {
        EXPECT_EQ(status(type, RawKind::TIME, RAW_MAX_WIDTH).code(),
                  StatusCode::INVALID_ARGUMENT);
    }
    EXPECT_TRUE(status(TagType::INT64, RawKind::TIME, RAW_MAX_WIDTH).ok());
}

// What passes: a protocol's raw that fits, and any scaled pair (D-396).
TEST(PointRules, AnIntegerTagWithAScaleOrAFittingRawPasses) {
    // A protocol's 64-bit unsigned raw that never passes INT64_MAX
    // (`mod10k`, D-398) fits an INT64 tag.
    PointRules decimal;
    decimal.tag_type = TagType::INT64;
    decimal.raw_kind = RawKind::UNSIGNED;
    decimal.raw_width = RAW_MAX_WIDTH;
    decimal.fits_int64 = true;
    EXPECT_TRUE(validate_point_rules(decimal).ok());
    // With a scale, both pass here.
    PointRules scaled;
    scaled.scale = ScaleRule{.integer = true, .gain_i = 1, .offset_i = 1};
    scaled.tag_type = TagType::UINT64;
    scaled.raw_kind = RawKind::SIGNED;
    EXPECT_TRUE(validate_point_rules(scaled).ok());
    scaled.tag_type = TagType::INT64;
    scaled.raw_kind = RawKind::UNSIGNED;
    scaled.raw_width = RAW_MAX_WIDTH;
    EXPECT_TRUE(validate_point_rules(scaled).ok());
}

// The uses `count` from `first` in health()'s table.
std::span<const HealthUse> view(std::uint32_t first, std::uint8_t count) {
    return health_uses(
        PointHealth{.table = &health(), .first = first, .count = count});
}

// A point views `count` uses from `first`, up to the end of its table.
TEST(PointRules, HealthUsesViewTheirPartOfTheTable) {
    EXPECT_EQ(view(0, ALL_USES).size(), ALL_USES);
    ASSERT_EQ(view(NO_SLOT_USE, 1).size(), 1U);
    EXPECT_EQ(view(NO_SLOT_USE, 1)[0], HealthUse(0, MISSING_SLOT));
    EXPECT_EQ(view(1, ALL_USES - 1).size(), ALL_USES - 1U);
}

// None past the table's end, and none without a table.
TEST(PointRules, NoHealthUsesPastTheirTable) {
    EXPECT_TRUE(view(1, ALL_USES).empty());
    EXPECT_TRUE(view(ALL_USES, 1).empty());
    EXPECT_TRUE(view(ALL_USES + 1, 0).empty());
    EXPECT_TRUE(health_uses(PointHealth{.table = nullptr, .count = 1}).empty());
}

// The rule and slot of a use, each across its whole range.
TEST(PointRules, AHealthUseHoldsItsRuleAndSlot) {
    constexpr auto LAST_RULE =
        static_cast<std::uint16_t>(MAX_HEALTH_RULES_PER_DEVICE - 1);
    constexpr auto LAST_SLOT = static_cast<CompanionSlot>(MAX_COMPANIONS - 1);
    const HealthUse last(LAST_RULE, LAST_SLOT);
    EXPECT_EQ(last.rule(), LAST_RULE);
    EXPECT_EQ(last.companion(), LAST_SLOT);
    const HealthUse first(0, LAST_SLOT);
    EXPECT_EQ(first.rule(), 0U);
    EXPECT_EQ(first.companion(), LAST_SLOT);
}

TEST(PointRules, EachFaultIsRefused) {
    const std::vector<std::function<void(PointRules&)>> faults{
        [](PointRules& rules) {
            rules.exponent = ExponentRule{.companion = 2};
        },
        [](PointRules& rules) { rules.time_companion = MISSING_SLOT; },
        [](PointRules& rules) {
            rules.quality_rules[0].companion = MISSING_SLOT;
        },
        [](PointRules& rules) {
            rules.quality_rules[0].hi = MAX_BIT_NUMBER + 1;
        },
        [](PointRules& rules) { rules.quality_rules[0].lo = 4; },
        [](PointRules& rules) { rules.quality_rules[0].entries[1].key = 0; },
        [](PointRules& rules) { rules.bits[1].bit = MAX_BIT_NUMBER + 1; },
        [](PointRules& rules) { rules.bits.resize(MAX_POINT_BITS + 1); },
        [](PointRules& rules) { rules.health.first = UNSORTED_USE; },
        [](PointRules& rules) { rules.health.first = NO_RULE_USE; },
        [](PointRules& rules) { rules.health.first = NO_SLOT_USE; },
        // Uses outside the table, and none.
        [](PointRules& rules) { rules.health.first = ALL_USES; },
        [](PointRules& rules) { rules.health.count = ALL_USES + 1; },
        [](PointRules& rules) { rules.health.table = nullptr; },
        [](PointRules& rules) {
            rules.double_point = DoublePointRule{
                .states = {{1, DoublePoint::OPEN}, {1, DoublePoint::CLOSED}}};
        },
        [](PointRules& rules) {
            rules.scale =
                ScaleRule{.form = ScaleRule::Form::DIVIDE_BY, .divide_by = 0};
        },
        // CF-517: an integer tag needs an integer scaling and no exponent.
        [](PointRules& rules) { rules.tag_type = TagType::INT64; },
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.tag_type = TagType::UINT64;
            rules.scale = ScaleRule{.form = ScaleRule::Form::DIVIDE_BY,
                                    .integer = true,
                                    .divide_by = DIVIDE_BY_10};
        },
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.tag_type = TagType::INT64;
            rules.scale = ScaleRule{.gain = HALF};
        },
        // A double point is an INT64 tag (CS 4.7, 5.4; #136 c21.2, D-393):
        // FLOAT64 (the valid rules' type) and UINT64 are refused.
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.double_point = DoublePointRule{
                .states = {{1, DoublePoint::OPEN}, {2, DoublePoint::CLOSED}}};
        },
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.tag_type = TagType::UINT64;
            rules.double_point = DoublePointRule{
                .states = {{1, DoublePoint::OPEN}, {2, DoublePoint::CLOSED}}};
        },
        // An enumeration is an INT64 tag without a scale.
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.has_enum = true;
        },
        [](PointRules& rules) {
            rules.exponent.reset();
            rules.tag_type = TagType::INT64;
            rules.has_enum = true;
            rules.scale = ScaleRule{.integer = true, .offset_i = 1};
        },
        [](PointRules& rules) {
            rules.device_time = DeviceTimeRule{.local = true};
        },
        [](PointRules& rules) {
            rules.companion_time = DeviceTimeRule{.local = true};
        },
    };
    for (std::size_t index = 0; index < faults.size(); ++index) {
        PointRules rules = valid();
        faults[index](rules);
        const Status status = validate_point_rules(rules);
        EXPECT_FALSE(status.ok()) << index;
        EXPECT_EQ(status.code(), StatusCode::INVALID_ARGUMENT) << index;
    }
}

TEST(PointRules, IntegerScaling) {
    EXPECT_TRUE(is_integer_scaling(ScaleRule{.integer = true, .gain_i = 2}));
    EXPECT_TRUE(is_integer_scaling(ScaleRule{
        .form = ScaleRule::Form::DIVIDE_BY, .integer = true, .divide_by = 1}));
    EXPECT_FALSE(is_integer_scaling(ScaleRule{
        .form = ScaleRule::Form::DIVIDE_BY, .integer = true, .divide_by = 2}));
    EXPECT_FALSE(is_integer_scaling(ScaleRule{.gain = 2.0}));
}

}  // namespace
}  // namespace scada::driver
