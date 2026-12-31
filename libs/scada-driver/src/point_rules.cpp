#include "scada/driver/point_rules.h"

#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/driver/raw_value.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver {

namespace {

Status refused(StaticString what) noexcept {
    return {StatusCode::INVALID_ARGUMENT, what};
}

bool slot_ok(const PointRules& rules, CompanionSlot slot) noexcept {
    return slot < rules.companions.size();
}

bool field_ok(bool has_field, std::uint8_t low, std::uint8_t high) noexcept {
    return !has_field || (low <= high && high <= MAX_BIT_NUMBER);
}

template <typename T, typename Key>
bool strictly_sorted(const std::vector<T>& items, Key key) noexcept {
    return std::adjacent_find(items.begin(), items.end(),
                              [&](const T& left, const T& right) {
                                  return key(left) >= key(right);
                              }) == items.end();
}

bool is_integer_tag(tag::TagType type) noexcept {
    return type == tag::TagType::INT64 || type == tag::TagType::UINT64;
}

}  // namespace

bool is_integer_scaling(const ScaleRule& scale) noexcept {
    if (!scale.integer) {
        return false;
    }
    return scale.form == ScaleRule::Form::GAIN || scale.divide_by == 1;
}

namespace {

// Without a scale, an integer tag holds every raw value the point can give,
// or none is written (#136 c21.9 P1, P2, D-396): a signed raw (sign-extended,
// a `field` too) can be negative, and an unsigned raw of 64 bits can pass
// INT64_MAX unless the protocol says it does not (`fits_int64`). With a scale
// it is stage 5's range check (CF-516) and the run time's OVERFLOW: the
// compile does no range arithmetic. A device time is an INT64 tag of
// nanoseconds (5.4; P5).
Status validate_integer_ranges(const PointRules& rules) noexcept {
    if (!rules.scale.has_value() && rules.tag_type == tag::TagType::UINT64 &&
        rules.raw_kind == RawKind::SIGNED) {
        return refused("a UINT64 tag cannot hold a signed raw type (CF-504)");
    }
    if (!rules.scale.has_value() && rules.tag_type == tag::TagType::INT64 &&
        rules.raw_kind == RawKind::UNSIGNED &&
        rules.raw_width == RAW_MAX_WIDTH && !rules.fits_int64) {
        return refused(
            "an INT64 tag cannot hold a 64-bit unsigned raw (CF-504)");
    }
    if (rules.raw_kind == RawKind::TIME &&
        rules.tag_type != tag::TagType::INT64) {
        return refused("a device time is an INT64 tag (CF-504)");
    }
    return {};
}

// The companion references and the bit and field numbers.
Status validate_references(const PointRules& rules) noexcept {
    if (rules.exponent.has_value() &&
        !slot_ok(rules, rules.exponent->companion)) {
        return refused("exponent companion slot out of range");
    }
    if (rules.time_companion.has_value() &&
        !slot_ok(rules, *rules.time_companion)) {
        return refused("time companion slot out of range");
    }
    for (const QualityRule& rule : rules.quality_rules) {
        if ((!rule.self && !slot_ok(rules, rule.companion)) ||
            !field_ok(rule.has_field, rule.lo, rule.hi) ||
            !strictly_sorted(rule.entries, [](const QualityRule::Entry& entry) {
                return entry.key;
            })) {
            return refused("quality rule not valid");
        }
    }
    const std::span<const HealthUse> uses = health_uses(rules.health);
    if (uses.size() != rules.health.count) {
        return refused("health rules outside their table");
    }
    for (const HealthUse& use : uses) {
        if (use.rule() >= rules.health.table->rules.size() ||
            !slot_ok(rules, use.companion())) {
            return refused("health rule not valid");
        }
        const HealthRule& rule = rules.health.table->rules[use.rule()];
        if (!field_ok(rule.has_field, rule.lo, rule.hi) ||
            !strictly_sorted(rule.good,
                             [](std::int64_t value) { return value; })) {
            return refused("health rule not valid");
        }
    }
    if (rules.bits.size() > MAX_POINT_BITS ||
        std::any_of(
            rules.bits.begin(), rules.bits.end(),
            [](const BitRule& bit) { return bit.bit > MAX_BIT_NUMBER; })) {
        return refused("bit number out of range");
    }
    return {};
}

// The tag and raw types the compile step pairs, each CF-504.
Status validate_tag_types(const PointRules& rules) noexcept {
    // CF-504 as the compile step gives it (`check_value_type` in
    // libscada-conf, decision D-115): a string raw is held by a STRING tag
    // only, and a STRING tag holds nothing else; a BOOL tag holds a bool raw
    // only; a counter holds no floating raw. The two must change together
    // (#169).
    if ((rules.tag_type == tag::TagType::STRING) !=
        (rules.raw_kind == RawKind::STRING)) {
        return refused(
            "a STRING tag needs a string raw type, and only it (CF-504)");
    }
    if (rules.tag_type == tag::TagType::BOOL &&
        rules.raw_kind != RawKind::BOOL) {
        return refused("a BOOL tag needs a bool raw type (CF-504)");
    }
    if (const Status status = validate_integer_ranges(rules); !status.ok()) {
        return status;
    }
    if (rules.counter.has_value() && rules.raw_kind == RawKind::FLOAT) {
        return refused("a counter cannot hold a floating raw type (CF-504)");
    }
    // Its codes are written as INT64 values (5.4), into no other tag type
    // (#136 c21.2, D-393).
    if (rules.double_point.has_value() &&
        rules.tag_type != tag::TagType::INT64) {
        return refused("a double point is an INT64 tag (CF-504)");
    }
    return {};
}

}  // namespace

std::span<const HealthUse> health_uses(const PointHealth& health) noexcept {
    if (health.count == 0 || health.table == nullptr) {
        return {};
    }
    const std::span<const HealthUse> all = health.table->uses;
    if (health.first > all.size() || health.count > all.size() - health.first) {
        return {};
    }
    return all.subspan(health.first, health.count);
}

Status validate_point_rules(const PointRules& rules) noexcept {
    if (const Status status = validate_references(rules); !status.ok()) {
        return status;
    }
    if (const Status status = validate_tag_types(rules); !status.ok()) {
        return status;
    }
    if (rules.double_point.has_value() &&
        !strictly_sorted(
            rules.double_point->states,
            [](const DoublePointRule::Entry& entry) { return entry.raw; })) {
        return refused("double point states not sorted");
    }
    if (rules.has_enum &&
        (rules.tag_type != tag::TagType::INT64 || rules.scale.has_value() ||
         !strictly_sorted(rules.enum_codes,
                          [](std::int64_t value) { return value; }))) {
        return refused("enumeration not valid");
    }
    if (rules.scale.has_value() &&
        rules.scale->form == ScaleRule::Form::DIVIDE_BY &&
        rules.scale->divide_by == 0) {
        return refused("divide_by must be positive");
    }
    if (is_integer_tag(rules.tag_type) &&
        ((rules.scale.has_value() && !is_integer_scaling(*rules.scale)) ||
         rules.exponent.has_value())) {
        return refused("integer value type needs an integer scaling (CF-517)");
    }
    if (is_integer_tag(rules.tag_type) && rules.raw_kind == RawKind::FLOAT &&
        !rules.has_enum && !rules.double_point.has_value()) {
        return refused("integer value type on a floating raw type (CF-504)");
    }
    if (rules.analog.has_value() &&
        (rules.tag_type != tag::TagType::FLOAT64 ||
         rules.analog->filter_ns < 0 ||
         (rules.analog->clamp && (!std::isfinite(rules.analog->min) ||
                                  !std::isfinite(rules.analog->max) ||
                                  rules.analog->min > rules.analog->max)))) {
        return refused("analog rule not valid (D-412)");
    }
    if ((rules.device_time.local && rules.device_time.zone == nullptr) ||
        (rules.companion_time.local && rules.companion_time.zone == nullptr)) {
        return refused("local device time without a zone");
    }
    return {};
}

}  // namespace scada::driver
