// The compile step's rules pass (configuration schemas 4.7, 5.3 to 5.5;
// D-185): the rules of each point that sample processing applies, read
// after the protocol's `configure` gave the raw kind and width, then the
// tag type they give.

#include "compile_rules.h"

#include "compile_reader.h"
#include "scada/common/large_allocator.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/name_pattern.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/zone_table.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

// The points of one device by name, for the keys that name a companion.
using Names = std::map<std::string, std::uint32_t, std::less<>>;

// Up to this many companions, a point's list is searched for a slot.
constexpr std::size_t SEARCHED_COMPANIONS = 32;

class RulesCompiler {
public:
    RulesCompiler(Reader& reader, NodeId device_node, CompiledDevice& device,
                  RulesContext& context)
        : reader_(&reader),
          device_node_(device_node),
          device_(&device),
          context_(&context) {
        for (std::size_t index = 0; index < device.points.size(); ++index) {
            names_.emplace(device.points[index].name,
                           static_cast<std::uint32_t>(index));
        }
    }

    // The device's `device_time` (4.6), before its points: over 4.6's
    // defaults.
    void device_time() {
        if (const std::optional<NodeId> node =
                reader_->child(device_node_, "device_time")) {
            device_time_ = time_rule(*node, DeviceTimeRule{});
        }
    }

    // A `device_time` map (4.6) merged key by key over `base` (CS, "How two
    // values merge": "Two maps are merged key by key"; D-245): at a device
    // over 4.6's defaults, at an address over the device's rule (CS 4.6,
    // A.2). A key the map leaves out keeps `base`'s; `zone: local` takes
    // the map's `tz`, else `base`'s zone when `base` is local. The merged
    // rule is checked: `zone: local` with no zone from either is CF-642. A
    // refusal is the reader's; the rule returned then is never used.
    DeviceTimeRule time_rule(NodeId node, const DeviceTimeRule& base) {
        DeviceTimeRule rule = base;
        // Words outside their set are refused, never read as the default.
        const std::optional<std::string_view> trust =
            word(node, "trust", {"unknown", "synced"},
                 base.synced ? "synced" : "unknown");
        const std::optional<std::string_view> zone_word =
            word(node, "zone", {"utc", "local"}, base.local ? "local" : "utc");
        if (!trust || !zone_word) {
            return rule;
        }
        rule.synced = *trust == "synced";
        if (*zone_word != "local") {
            rule.local = false;
            rule.zone = nullptr;
            return rule;
        }
        const std::optional<NodeId> zone_name = reader_->child(node, "tz");
        if (!zone_name) {
            if (!base.local) {
                reader_->refuse(FRAMEWORK_REFUSAL_MISSING, node,
                                "`zone: local` needs `tz`");
            }
            return rule;  // the zone of a local `base`
        }
        rule.local = false;
        rule.zone = zone(*zone_name);
        rule.local = rule.zone != nullptr;
        return rule;
    }

    // The table of the zone named at `node`, asked once per name, read or
    // not: a zone that cannot be read is refused at each device naming it.
    const ZoneTable* zone(NodeId node) {
        const std::string_view name = document().text(node);
        if (const auto found = context_->by_name.find(name);
            found != context_->by_name.end()) {
            return found->second;
        }
        if (const auto failed = context_->unreadable.find(name);
            failed != context_->unreadable.end()) {
            refuse_zone(node, name, failed->second);
            return nullptr;
        }
        if (context_->source == nullptr || context_->owned == nullptr) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "no zone tables are given to the compile");
            return nullptr;
        }
        Result<ZoneTable> table = context_->source->zone(name);
        if (!table.ok()) {
            const auto kept =
                context_->unreadable
                    .emplace(std::string(name),
                             std::string(table.status().message()))
                    .first;
            refuse_zone(node, name, kept->second);
            return nullptr;
        }
        context_->owned->push_back(
            std::make_unique<ZoneTable>(std::move(table).value()));
        const ZoneTable* kept = context_->owned->back().get();
        context_->by_name.emplace(std::string(name), kept);
        return kept;
    }

    void refuse_zone(NodeId node, std::string_view name, std::string_view why) {
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "the zone \"" + std::string(name) +
                            "\" cannot be read: " + std::string(why));
    }

    // The time rule of the point at `node`: its address's `device_time`,
    // else the device's (D-245).
    DeviceTimeRule address_time(NodeId node) {
        const std::optional<NodeId> address = reader_->child(node, "address");
        if (!address) {
            return device_time_;
        }
        const std::optional<NodeId> own =
            reader_->child(*address, "device_time");
        return own ? time_rule(*own, device_time_) : device_time_;
    }

    // A point the file does not hold (an identity check's address): its
    // type from its raw kind.
    void synthesized(CompiledPoint& point) {
        point.rules.tag_type = derived(conf::NodeId{0}, point.rules, false);
        point.rules.device_time = device_time_;
    }

    void point(NodeId node, CompiledPoint& point) {
        PointRules& rules = point.rules;
        scale(node, rules);
        exponent(node, rules);
        quality(node, rules);
        source_time(node, rules);
        raw_range(node, rules);
        tag_type(node, rules);
        rules.device_time = address_time(node);
        rules.companion_time = device_time_;  // the companion's: see below
        markers(node, rules);
        counter(node, rules);
        double_point(node, rules);
        enumeration(node, rules);
    }

private:
    [[nodiscard]] const Document& document() const {
        return reader_->document();
    }

    // The word at `key` of `map`, one of `words`; `fallback` when absent.
    // Another word is refused at it (a second line behind the schemas).
    std::optional<std::string_view> word(
        NodeId map, std::string_view key,
        std::initializer_list<std::string_view> words,
        std::string_view fallback) {
        const std::optional<NodeId> node = reader_->child(map, key);
        if (!node) {
            return fallback;
        }
        const std::string_view text = document().kind(*node) == NodeKind::SCALAR
                                          ? document().text(*node)
                                          : std::string_view();
        for (const std::string_view allowed : words) {
            if (text == allowed) {
                return allowed;
            }
        }
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                        "`" + std::string(key) + "` is not one of its words");
        return std::nullopt;
    }

    // The slot of the companion at `index` among `rules`' companions,
    // added when it is new. Past MAX_COMPANIONS, which only a device of
    // more than 65,536 points reaches (CF-414), refused.
    // A short list is searched; a long one, which `quality_from` may make
    // as long as the device has points, through a map of the point being
    // compiled, so that 65,535 companions cost no 2 billion comparisons.
    std::optional<CompanionSlot> slot(NodeId place, PointRules& rules,
                                      std::uint32_t index) {
        if (const std::optional<CompanionSlot> known =
                known_slot(rules, index)) {
            return known;
        }
        if (rules.companions.size() >= MAX_COMPANIONS) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, place,
                            "a point has more than " +
                                std::to_string(MAX_COMPANIONS) + " companions");
            return std::nullopt;
        }
        const auto added = static_cast<CompanionSlot>(rules.companions.size());
        rules.companions.push_back(index);
        if (slots_of_ == &rules) {
            slot_at_.emplace(index, added);
        }
        return added;
    }

    // The slot `index` already has among `rules`' companions.
    std::optional<CompanionSlot> known_slot(const PointRules& rules,
                                            std::uint32_t index) {
        if (rules.companions.size() <= SEARCHED_COMPANIONS) {
            const auto found = std::ranges::find(rules.companions, index);
            if (found == rules.companions.end()) {
                return std::nullopt;
            }
            return static_cast<CompanionSlot>(found - rules.companions.begin());
        }
        if (slots_of_ != &rules || slot_at_.size() != rules.companions.size()) {
            slots_of_ = &rules;
            slot_at_.clear();
            for (std::size_t slot = 0; slot < rules.companions.size(); ++slot) {
                slot_at_.emplace(rules.companions[slot],
                                 static_cast<CompanionSlot>(slot));
            }
        }
        const auto found = slot_at_.find(index);
        return found == slot_at_.end() ? std::nullopt
                                       : std::optional(found->second);
    }

    // The companion named by the scalar at `node`: a point of the device.
    std::optional<CompanionSlot> companion(NodeId node, PointRules& rules) {
        const std::string_view name = document().kind(node) == NodeKind::SCALAR
                                          ? document().text(node)
                                          : std::string_view();
        const auto found = names_.find(name);
        if (found == names_.end()) {
            reader_->refuse(FRAMEWORK_REFUSAL_TARGET, node,
                            "no point of the device is named \"" +
                                std::string(name) + "\"");
            return std::nullopt;
        }
        return slot(node, rules, found->second);
    }

    // `scale` (4.7): `{ gain, offset }` or `{ divide_by, offset }`; an
    // absent gain is 1 and an absent offset 0. Integer when each value
    // given is written as an integer (1.2).
    void scale(NodeId point, PointRules& rules) {
        const std::optional<NodeId> node = reader_->child(point, "scale");
        if (!node) {
            return;
        }
        if (reader_->child(*node, "gain") &&
            reader_->child(*node, "divide_by")) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                            "`scale` takes `gain` or `divide_by`, not both");
            return;
        }
        ScaleRule scale;
        bool integer = true;
        if (const std::optional<NodeId> gain = reader_->child(*node, "gain")) {
            integer = number(*gain, "scale.gain", scale.gain, scale.gain_i) &&
                      integer;
        }
        if (const std::optional<NodeId> offset =
                reader_->child(*node, "offset")) {
            integer =
                number(*offset, "scale.offset", scale.offset, scale.offset_i) &&
                integer;
        }
        if (const std::optional<NodeId> divide =
                reader_->child(*node, "divide_by")) {
            scale.form = ScaleRule::Form::DIVIDE_BY;
            const Result<std::uint64_t> read =
                conf::to_uint64(document(), *divide);
            if (!read.ok() || read.value() == 0) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *divide,
                                "`scale.divide_by` is not a positive integer");
            } else {
                scale.divide_by = read.value();
            }
        }
        scale.integer = integer;
        rules.scale = scale;
    }

    // A number of `scale`: its binary64 value, and its integer value when
    // it is written as one that fits int64. True for an integer.
    bool number(NodeId node, std::string_view key, double& value,
                std::int64_t& integer) {
        const Result<double> read = conf::to_decimal(document(), node);
        if (!read.ok()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "`" + std::string(key) + "` is not a number");
            return false;
        }
        value = read.value();
        if (!conf::is_integer_form(document(), node)) {
            return false;
        }
        const Result<std::int64_t> whole = conf::to_int64(document(), node);
        if (!whole.ok()) {
            return false;  // beyond int64: a binary64 scaling (CF-517)
        }
        integer = whole.value();
        return true;
    }

    // `exponent_from: { point, direction }` (4.7).
    void exponent(NodeId point, PointRules& rules) {
        const std::optional<NodeId> node =
            reader_->child(point, "exponent_from");
        if (!node) {
            return;
        }
        const std::optional<NodeId> named = reader_->child(*node, "point");
        if (!named) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, *node,
                            "`exponent_from` names no point");
            return;
        }
        const std::optional<std::string_view> direction =
            word(*node, "direction", {"multiply", "divide"}, "multiply");
        const std::optional<CompanionSlot> slot = companion(*named, rules);
        if (slot && direction) {
            rules.exponent = ExponentRule{.companion = *slot,
                                          .divide = *direction == "divide"};
        }
    }

    // `quality_from` (4.7): a list of `{ point, bit | field, map }`.
    void quality(NodeId point, PointRules& rules) {
        for (const NodeId item : reader_->items(point, "quality_from")) {
            QualityRule rule;
            const std::optional<NodeId> named = reader_->child(item, "point");
            if (!named) {
                reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                                "a quality rule names no point");
                continue;
            }
            if (reader_->text(item, "point") == "self") {
                rule.self = true;
            } else if (const std::optional<CompanionSlot> slot =
                           companion(*named, rules)) {
                rule.companion = *slot;
            } else {
                continue;
            }
            if (!field(item, rule.has_field, rule.lo, rule.hi) ||
                !quality_map(item, rule)) {
                continue;
            }
            rules.quality_rules.push_back(std::move(rule));
        }
    }

    // `bit: n` or `field: [lo, hi]` of a rule, when given.
    bool field(NodeId rule, bool& has_field, std::uint8_t& low,
               std::uint8_t& high) {
        const Range bits{.lo = 0, .hi = MAX_BIT_NUMBER};
        if (const std::optional<NodeId> bit = reader_->child(rule, "bit")) {
            const std::optional<std::int64_t> number =
                reader_->integer_at(*bit, "bit", bits);
            if (!number) {
                return false;
            }
            has_field = true;
            low = static_cast<std::uint8_t>(*number);
            high = low;
            return true;
        }
        const std::span<const NodeId> ends = reader_->items(rule, "field");
        if (ends.empty()) {
            return true;
        }
        const std::optional<std::int64_t> first =
            ends.size() == 2 ? reader_->integer_at(ends[0], "field", bits)
                             : std::nullopt;
        const std::optional<std::int64_t> last =
            first ? reader_->integer_at(ends[1], "field", bits) : std::nullopt;
        if (!first || !last || *first > *last) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, ends[0],
                            "`field` is not [lo, hi] of bits 0 to 63");
            return false;
        }
        has_field = true;
        low = static_cast<std::uint8_t>(*first);
        high = static_cast<std::uint8_t>(*last);
        return true;
    }

    // The `map` of a quality rule: integer keys and `default`, each to a
    // quality or a list of a quality and flags.
    bool quality_map(NodeId rule, QualityRule& out) {
        const std::optional<NodeId> map = reader_->child(rule, "map");
        if (!map || document().kind(*map) != NodeKind::MAP) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, rule,
                            "a quality rule has no map");
            return false;
        }
        std::map<std::int64_t, QualityMark> entries;
        for (const conf::Entry& entry : document().entries(*map)) {
            const std::optional<QualityMark> mark = quality_mark(entry.value);
            if (!mark) {
                return false;
            }
            if (document().text(entry.key) == "default") {
                out.otherwise = *mark;
                continue;
            }
            const Result<std::int64_t> key =
                conf::to_int64(document(), entry.key);
            if (!key.ok() || !entries.emplace(key.value(), *mark).second) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, entry.key,
                                "a quality map key is not a distinct integer");
                return false;
            }
        }
        for (const auto& [key, mark] : entries) {
            out.entries.push_back(QualityRule::Entry{.key = key, .mark = mark});
        }
        return true;
    }

    // `good`, `uncertain`, `bad`, or a list of one of them and flags.
    std::optional<QualityMark> quality_mark(NodeId node) {
        if (document().kind(node) == NodeKind::SCALAR) {
            return quality_word(node);
        }
        const std::span<const NodeId> items = document().items(node);
        if (items.empty()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "a quality mark is empty");
            return std::nullopt;
        }
        std::optional<QualityMark> mark = quality_word(items[0]);
        for (std::size_t index = 1; mark && index < items.size(); ++index) {
            const std::optional<std::uint16_t> one = flag(items[index]);
            if (!one) {
                return std::nullopt;
            }
            mark->flags = static_cast<std::uint16_t>(mark->flags | *one);
        }
        return mark;
    }

    std::optional<QualityMark> quality_word(NodeId node) {
        const std::string_view word = document().text(node);
        if (word == "good") {
            return QualityMark{.quality = tag::Quality::GOOD};
        }
        if (word == "uncertain") {
            return QualityMark{.quality = tag::Quality::UNCERTAIN};
        }
        if (word == "bad") {
            return QualityMark{.quality = tag::Quality::BAD};
        }
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "a quality is good, uncertain or bad");
        return std::nullopt;
    }

    // A flag a configuration may give (CONFIG_FLAGS_MASK).
    std::optional<std::uint16_t> flag(NodeId node) {
        const std::string_view word = document().text(node);
        if (word == "OUT_OF_RANGE") {
            return tag::to_raw(tag::QualityFlag::OUT_OF_RANGE);
        }
        if (word == "OVERFLOW") {
            return tag::to_raw(tag::QualityFlag::OVERFLOW);
        }
        if (word == "BLOCKED") {
            return tag::to_raw(tag::QualityFlag::BLOCKED);
        }
        if (word == "TEST") {
            return tag::to_raw(tag::QualityFlag::TEST);
        }
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "a flag is OUT_OF_RANGE, OVERFLOW, BLOCKED or TEST");
        return std::nullopt;
    }

    // `source_time_from: <point>` (4.7).
    void source_time(NodeId point, PointRules& rules) {
        if (const std::optional<NodeId> named =
                reader_->child(point, "source_time_from")) {
            rules.time_companion = companion(*named, rules);
        }
    }

    // `raw_range: [min, max]` (4.7).
    void raw_range(NodeId point, PointRules& rules) {
        const std::span<const NodeId> ends = reader_->items(point, "raw_range");
        if (ends.empty()) {
            return;
        }
        const std::optional<double> min =
            ends.size() == 2 ? reader_->decimal_at(ends[0]) : std::nullopt;
        const std::optional<double> max =
            ends.size() == 2 ? reader_->decimal_at(ends[1]) : std::nullopt;
        if (!min || !max || *min > *max) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, ends[0],
                            "`raw_range` is not [min, max]");
            return;
        }
        rules.raw_range = RawRange{.min = *min, .max = *max};
    }

    // A number of a range. `to_decimal` refuses 0 (CF-203 is for a
    // scaling), so a bound written as an integer is read as one.
    // The tag type (4.7): `value_type` when given; otherwise derived.
    void tag_type(NodeId point, PointRules& rules) {
        rules.tag_type = derived(point, rules);
        const std::optional<NodeId> given = reader_->child(point, "value_type");
        if (!given) {
            return;
        }
        const std::optional<tag::TagType> type =
            value_type_of(reader_->text(point, "value_type").value_or(""));
        if (!type) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *given,
                            "`value_type` is not a type of 4.7");
            return;
        }
        rules.tag_type = *type;
    }

    // "Derived value type" of 4.7: a bit, a coil or a `bool` raw type gives
    // BOOL; `kind: double_point` and `enum` give INT64; a string raw type
    // STRING; a floating raw type, an exponent or a scaling that is not of
    // integers FLOAT64; any other integer INT64 (UINT64 for an unsigned
    // raw type of 64 bits that can pass INT64_MAX: not a `mod10k`, D-398).
    [[nodiscard]] tag::TagType derived(NodeId point, const PointRules& rules,
                                       bool in_file = true) const {
        if (in_file && (reader_->text(point, "kind") == "double_point" ||
                        reader_->child(point, "enum"))) {
            return tag::TagType::INT64;
        }
        switch (rules.raw_kind) {
            case RawKind::BOOL:
                return tag::TagType::BOOL;
            case RawKind::STRING:
                return tag::TagType::STRING;
            case RawKind::FLOAT:
                return tag::TagType::FLOAT64;
            case RawKind::SIGNED:
            case RawKind::UNSIGNED:
            case RawKind::TIME:
                break;
        }
        if (rules.exponent ||
            (rules.scale && !is_integer_scaling(*rules.scale))) {
            return tag::TagType::FLOAT64;
        }
        return rules.raw_kind == RawKind::UNSIGNED &&
                       rules.raw_width == RAW_MAX_WIDTH && !rules.fits_int64
                   ? tag::TagType::UINT64
                   : tag::TagType::INT64;
    }

    // --- Invalid values (4.7) ------------------------------------------

    // The name of the point's raw type in the map form of `invalid_values`
    // (`{ uint16: [...], float32: [...] }`), from its raw kind and width.
    [[nodiscard]] static std::string raw_type_name(const PointRules& rules) {
        switch (rules.raw_kind) {
            case RawKind::BOOL:
                return "bool";
            case RawKind::SIGNED:
                return "int" + std::to_string(rules.raw_width);
            case RawKind::UNSIGNED:
                return "uint" + std::to_string(rules.raw_width);
            case RawKind::FLOAT:
                return "float" + std::to_string(rules.raw_width);
            case RawKind::STRING:
                return "string";
            case RawKind::TIME:
                break;
        }
        // `epoch` and `datetime` are converted to a time (A.2): the raw
        // kind no longer says which, so no key of the map applies.
        return {};
    }

    // `invalid_values`: a list of entries; a map from raw type to a list,
    // as `defaults` give it, of which the point's own raw type applies.
    void markers(NodeId point, PointRules& rules) {
        // `on_invalid` is checked even when no marker uses it.
        const std::optional<InvalidMarker> fallback = on_invalid(point, rules);
        std::optional<NodeId> node = reader_->child(point, "invalid_values");
        if (!node || !fallback) {
            return;
        }
        if (document().kind(*node) == NodeKind::MAP) {
            const std::string name = raw_type_name(rules);
            node = name.empty() ? std::nullopt : reader_->child(*node, name);
            if (!node) {
                return;
            }
        }
        for (const NodeId item : document().items(*node)) {
            if (const std::optional<InvalidMarker> marker =
                    invalid_marker(item, rules, *fallback)) {
                rules.markers.push_back(*marker);
            }
        }
    }

    // `on_invalid`: the action of an entry that gives none; `bad` when the
    // point gives none either.
    std::optional<InvalidMarker> on_invalid(NodeId point,
                                            const PointRules& rules) {
        InvalidMarker marker;
        if (const std::optional<NodeId> node =
                reader_->child(point, "on_invalid")) {
            if (!action(*node, rules, marker)) {
                return std::nullopt;
            }
        }
        return marker;
    }

    // One entry: a bare pattern, or `{ raw, action, flags, reason }`.
    std::optional<InvalidMarker> invalid_marker(NodeId item,
                                                const PointRules& rules,
                                                const InvalidMarker& fallback) {
        InvalidMarker marker = fallback;
        const bool bare = document().kind(item) == NodeKind::SCALAR;
        const std::optional<NodeId> raw =
            bare ? std::optional<NodeId>(item) : reader_->child(item, "raw");
        if (!raw) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                            "an invalid value has no raw pattern");
            return std::nullopt;
        }
        if (!pattern(*raw, rules, marker)) {
            return std::nullopt;
        }
        if (bare) {
            return marker;
        }
        if (const std::optional<NodeId> node = reader_->child(item, "action")) {
            if (!action(*node, rules, marker)) {
                return std::nullopt;
            }
        }
        for (const NodeId name : reader_->items(item, "flags")) {
            const std::optional<std::uint16_t> one = flag(name);
            if (!one) {
                return std::nullopt;
            }
            marker.flags = static_cast<std::uint16_t>(marker.flags | *one);
        }
        return marker;
    }

    // A raw pattern of the point's raw width (2.3), or `nan` for a
    // floating raw type.
    bool pattern(NodeId node, const PointRules& rules, InvalidMarker& out) {
        if (document().kind(node) == NodeKind::SCALAR &&
            document().text(node) == "nan") {
            if (rules.raw_kind != RawKind::FLOAT) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                                "`nan` is a marker of a floating raw type");
                return false;
            }
            out.any_nan = true;
            return true;
        }
        const Result<std::uint64_t> read =
            conf::to_raw_pattern(document(), node, rules.raw_width);
        if (!read.ok()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "the pattern does not fit the raw type");
            return false;
        }
        out.pattern = read.value();
        return true;
    }

    // `bad`, `keep_last` or `{ substitute: <value> }`.
    bool action(NodeId node, const PointRules& rules, InvalidMarker& out) {
        if (document().kind(node) == NodeKind::SCALAR) {
            const std::string_view word = document().text(node);
            if (word == "bad" || word == "keep_last") {
                out.action = word == "bad" ? InvalidAction::BAD
                                           : InvalidAction::KEEP_LAST;
                return true;
            }
        } else if (const std::optional<NodeId> value =
                       reader_->child(node, "substitute")) {
            const std::optional<TagValue> substitute =
                reader_->value_at(*value, rules.tag_type);
            if (!substitute) {
                return false;
            }
            out.action = InvalidAction::SUBSTITUTE;
            out.substitute = *substitute;
            return true;
        }
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "an action is bad, keep_last or { substitute }");
        return false;
    }

    // A value of the tag's type (a substitute). A STRING point takes none:
    // its raw value never matches a marker (InvalidMarker).
    // --- Counters, double points, enumerations (5.3, 5.5) ---------------

    // `kind: counter` with `counter: { limit, at_limit, on_decrease }`.
    void counter(NodeId point, PointRules& rules) {
        if (reader_->text(point, "kind") != "counter") {
            return;
        }
        CounterRule rule{.limit = width_mask(rules.raw_width)};
        const std::optional<NodeId> node = reader_->child(point, "counter");
        if (node) {
            if (const std::optional<NodeId> limit =
                    reader_->child(*node, "limit")) {
                const Result<std::uint64_t> read =
                    conf::to_uint64(document(), *limit);
                if (!read.ok()) {
                    reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *limit,
                                    "`counter.limit` is not a whole number");
                    return;
                }
                if (read.value() > width_mask(rules.raw_width)) {
                    reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *limit,
                                    "`counter.limit` is beyond the raw width");
                    return;
                }
                rule.limit = read.value();
            }
            const std::optional<std::string_view> at_limit =
                word(*node, "at_limit", {"wrap", "saturate"}, "wrap");
            const std::optional<std::string_view> decrease = word(
                *node, "on_decrease", {"accept", "hold", "reset"}, "accept");
            if (!at_limit || !decrease) {
                return;
            }
            rule.saturate = *at_limit == "saturate";
            if (*decrease == "hold") {
                rule.on_decrease = CounterRule::OnDecrease::HOLD;
            } else if (*decrease == "reset") {
                rule.on_decrease = CounterRule::OnDecrease::RESET;
            }
        }
        rules.counter = rule;
    }

    // `kind: double_point`: `states` maps the device's codes to 0 to 3;
    // with none, the device gives the codes themselves (two bits, 5.3).
    void double_point(NodeId point, PointRules& rules) {
        if (reader_->text(point, "kind") != "double_point") {
            return;
        }
        DoublePointRule rule;
        const std::optional<NodeId> states = reader_->child(point, "states");
        if (!states && needs_states(point)) {
            // CS 5.3: the field and integer shapes need `states` (CF-613):
            // devices code a position differently, and the identity could
            // show a closed breaker as open.
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, point,
                            "a double point of a field or an integer needs "
                            "`states`");
            return;
        }
        if (!states) {
            for (const DoublePoint code :
                 {DoublePoint::INTERMEDIATE, DoublePoint::OPEN,
                  DoublePoint::CLOSED, DoublePoint::BAD_STATE}) {
                rule.states.push_back(
                    {.raw = static_cast<std::int64_t>(code), .code = code});
            }
            rules.double_point = std::move(rule);
            return;
        }
        std::map<std::int64_t, DoublePoint> codes;
        for (const conf::Entry& entry : document().entries(*states)) {
            const Result<std::int64_t> raw =
                conf::to_int64(document(), entry.key);
            const std::optional<std::int64_t> code = reader_->integer_at(
                entry.value, "states", Range{.lo = 0, .hi = 3});
            if (!code) {
                return;
            }
            // `1` and `0x1` are one code: a second key is refused, never
            // dropped with the rule.
            if (!raw.ok() ||
                !codes.emplace(raw.value(), static_cast<DoublePoint>(*code))
                     .second) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, entry.key,
                                "a state is not a distinct integer");
                return;
            }
        }
        for (const auto& [raw, code] : codes) {
            rule.states.push_back({.raw = raw, .code = code});
        }
        rules.double_point = std::move(rule);
    }

    // CS 5.3 and A.2, as validation reads them (CF-613): a double point
    // that is read, whose address is a field or an integer (a `field`, a
    // `register` or `parts`, and no `on`), needs `states`. The two- and
    // three-bit and two-coil shapes take the identity; a `wo` point is
    // never read.
    [[nodiscard]] bool needs_states(NodeId point) const {
        if (reader_->text(point, "access") == "wo") {
            return false;
        }
        const std::optional<NodeId> address = reader_->child(point, "address");
        return address && !reader_->child(*address, "on") &&
               (reader_->child(*address, "field") ||
                reader_->child(*address, "register") ||
                reader_->child(*address, "parts"));
    }

    // A table named `name` in the `enums` map under `owner`, if any.
    [[nodiscard]] std::optional<NodeId> enum_table(NodeId owner,
                                                   std::string_view name) {
        const std::optional<NodeId> enums = reader_->child(owner, "enums");
        return enums ? reader_->child(*enums, name) : std::nullopt;
    }

    // `enum` (5.5): an inline map of codes, or the name of a table: the
    // device's `enums` first, then the file's root `enums`, which holds the
    // tables of `enums.yaml` the process's points name (CS 5.5, 13.3). The
    // loader refuses a name in neither; this is a second line (D-185).
    void enumeration(NodeId point, PointRules& rules) {
        const std::optional<NodeId> node = reader_->child(point, "enum");
        if (!node) {
            return;
        }
        std::optional<NodeId> table = node;
        if (document().kind(*node) == NodeKind::SCALAR) {
            const std::string_view name = document().text(*node);
            table = enum_table(device_node_, name);
            if (!table) {
                table = enum_table(document().root(), name);
            }
            if (!table) {
                reader_->refuse(FRAMEWORK_REFUSAL_TARGET, *node,
                                "the enumeration \"" + std::string(name) +
                                    "\" is in neither the device's `enums` "
                                    "nor the file's");
                return;
            }
        }
        std::vector<std::int64_t> codes;
        for (const conf::Entry& entry : document().entries(*table)) {
            const Result<std::int64_t> code =
                conf::to_int64(document(), entry.key);
            if (!code.ok()) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, entry.key,
                                "an enumeration code is not an integer");
                return;
            }
            codes.push_back(code.value());
        }
        std::sort(codes.begin(), codes.end());
        codes.erase(std::unique(codes.begin(), codes.end()), codes.end());
        rules.has_enum = true;
        rules.enum_codes = std::move(codes);
    }

    // --- Identity, restart and health (4.8, 4.9) --------------------------

public:
    // `identify` (4.8): each check names a point, or reads an `address`
    // whose point the framework added after the file's points.
    void identify(std::size_t file_points) {
        std::size_t next_address = file_points;
        for (const NodeId item : list_of("identify")) {
            std::optional<std::uint32_t> index;
            if (reader_->child(item, "address")) {
                // As many as `add_identity_points` added: the caller
                // checked the count.
                index = static_cast<std::uint32_t>(next_address++);
            } else if (const std::optional<NodeId> named =
                           reader_->child(item, "point")) {
                index = point_index(*named);
            } else {
                reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                                "an identity check has no point or address");
            }
            if (!index) {
                continue;
            }
            if (std::optional<IdentityCheck> check =
                    identity_check(item, *index)) {
                device_->identify.push_back(std::move(*check));
            }
        }
    }

    // `restart_indication` (4.9): `{ point, rule }`.
    void restart() {
        for (const NodeId item : list_of("restart_indication")) {
            const std::optional<NodeId> named = reader_->child(item, "point");
            const std::optional<NodeId> rule_node =
                reader_->child(item, "rule");
            if (!named || !rule_node) {
                reader_->refuse(
                    FRAMEWORK_REFUSAL_MISSING, item,
                    "a restart indication needs a point and a rule");
                continue;
            }
            const std::optional<std::uint32_t> index = point_index(*named);
            if (!index) {
                continue;
            }
            const PointRules& target = device_->points[*index].rules;
            RestartRule rule{.point = *index};
            if (document().kind(*rule_node) == NodeKind::SCALAR) {
                const std::string_view text = document().text(*rule_node);
                if (text != "decreases" && text != "changes") {
                    reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *rule_node,
                                    "a restart rule is decreases, changes or "
                                    "{ equals }");
                    continue;
                }
                rule.kind = text == "changes" ? RestartRule::Kind::CHANGES
                                              : RestartRule::Kind::DECREASES;
            } else if (const std::optional<NodeId> value =
                           reader_->child(*rule_node, "equals")) {
                const std::optional<ExpectedValue> expected =
                    expected_of(*value, target.tag_type);
                if (!expected) {
                    continue;
                }
                rule.kind = RestartRule::Kind::EQUALS;
                rule.value = *expected;
            } else {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *rule_node,
                                "a restart rule is decreases, changes or "
                                "{ equals }");
                continue;
            }
            const Status valid = validate_restart_rule(
                rule, target.tag_type, target.raw_kind == RawKind::TIME);
            if (!valid.ok()) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *rule_node,
                                std::string(valid.message()));
                continue;
            }
            device_->restart_indication.push_back(std::move(rule));
        }
    }

    // `health` (4.9): `{ point, good_when, applies_to, comm_fail }`, a rule
    // on each point it applies to, with the health point a companion. A
    // health rule never applies to a health point, its own or another's
    // (the lead's ruling on #242): its own would be its own companion and
    // hold itself BAD, and the ring check would refuse what validation
    // accepts. Each rule's `applies_to` is first resolved and counted as
    // validation resolves it (D-204, #136): past MAX_HEALTH_RULES_PER_POINT
    // rules on one point the device is refused (CF-617) before any rule is
    // placed, so the rules a point holds, and the work to place them, are
    // bounded as validation bounds them.
    void health(std::size_t file_points) {
        const std::span<const NodeId> health_rules = list_of("health");
        if (health_rules.empty()) {
            return;
        }
        // A rule's place is 16 bits (HealthUse). Validation never writes
        // more (CS 1.3: a sequence holds at most 65,536 entries); the
        // loader bounds only the file's nodes, so more is refused here,
        // before any rule is resolved.
        if (health_rules.size() > MAX_HEALTH_RULES_PER_DEVICE) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE,
                            health_rules[MAX_HEALTH_RULES_PER_DEVICE],
                            "a device has more than " +
                                std::to_string(MAX_HEALTH_RULES_PER_DEVICE) +
                                " health rules");
            return;
        }
        const std::vector<bool> health_points =
            health_points_of(health_rules, file_points);
        sort_names(file_points);
        const std::optional<std::vector<std::optional<RuleScope>>> scopes =
            resolve_all(health_rules);
        if (!scopes) {
            return;
        }
        // Each rule once, on the device.
        device_->health = std::make_unique<HealthTable>();
        std::vector<ParsedRule> parsed;
        for (std::size_t number = 0; number < health_rules.size(); ++number) {
            const std::optional<RuleScope>& scope = (*scopes)[number];
            if (scope) {
                parse_rule(health_rules[number], *scope, parsed);
            }
        }
        if (!reader_->ok()) {
            return;
        }
        place_uses(parsed, health_points);
    }

private:
    // The file's points that some rule of `rules` names as its health
    // point.
    [[nodiscard]] std::vector<bool> health_points_of(
        std::span<const NodeId> rules, std::size_t file_points) const {
        std::vector<bool> marked(file_points, false);
        for (const NodeId item : rules) {
            const std::optional<NodeId> named = reader_->child(item, "point");
            if (!named || document().kind(*named) != NodeKind::SCALAR) {
                continue;
            }
            const auto found = names_.find(document().text(*named));
            if (found != names_.end() && found->second < file_points) {
                marked[found->second] = true;
            }
        }
        return marked;
    }

    // The file's point names in validation's order (by name), and each
    // point's place in it.
    void sort_names(std::size_t file_points) {
        std::vector<std::uint32_t> order(file_points);
        for (std::size_t index = 0; index < file_points; ++index) {
            order[index] = static_cast<std::uint32_t>(index);
        }
        std::ranges::sort(order, std::less<>{}, [this](std::uint32_t index) {
            return std::string_view(device_->points[index].name);
        });
        by_name_.clear();
        point_at_ = order;
        place_of_.assign(file_points, 0);
        for (std::size_t place = 0; place < order.size(); ++place) {
            by_name_.emplace_back(device_->points[order[place]].name);
            place_of_[order[place]] = place;
        }
    }

    // The items of the device's list at `key`; a key in another form is
    // refused, never read as an empty list (a device to be identity
    // checked must not run unchecked).
    std::span<const NodeId> list_of(std::string_view key) {
        const std::optional<NodeId> node = reader_->child(device_node_, key);
        if (!node) {
            return {};
        }
        if (document().kind(*node) != NodeKind::SEQUENCE) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                            "`" + std::string(key) + "` is not a list");
            return {};
        }
        return document().items(*node);
    }

    std::optional<std::uint32_t> point_index(NodeId node) {
        const std::string_view name = document().kind(node) == NodeKind::SCALAR
                                          ? document().text(node)
                                          : std::string_view();
        const auto found = names_.find(name);
        if (found == names_.end()) {
            reader_->refuse(FRAMEWORK_REFUSAL_TARGET, node,
                            "no point of the device is named \"" +
                                std::string(name) + "\"");
            return std::nullopt;
        }
        return found->second;
    }

    std::optional<IdentityCheck> identity_check(NodeId item,
                                                std::uint32_t index) {
        const tag::TagType type = device_->points[index].rules.tag_type;
        IdentityCheck check;
        check.point = index;
        if (const std::optional<NodeId> node = reader_->child(item, "equals")) {
            check.kind = IdentityCheck::Kind::EQUALS;
            if (!expect_into(*node, type, check)) {
                return std::nullopt;
            }
        } else if (const std::optional<NodeId> listed =
                       reader_->child(item, "in")) {
            check.kind = IdentityCheck::Kind::IN;
            for (const NodeId value : document().items(*listed)) {
                if (!expect_into(value, type, check)) {
                    return std::nullopt;
                }
            }
        } else if (const std::optional<NodeId> range =
                       reader_->child(item, "range")) {
            check.kind = IdentityCheck::Kind::RANGE;
            for (const NodeId value : document().items(*range)) {
                if (!expect_into(value, type, check)) {
                    return std::nullopt;
                }
            }
        } else if (const std::optional<std::string_view> pattern =
                       reader_->text(item, "pattern")) {
            check.kind = IdentityCheck::Kind::PATTERN;
            check.pattern = std::string(*pattern);
        }
        const Status valid = validate_identity_check(check, type);
        if (!valid.ok()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, item,
                            std::string(valid.message()));
            return std::nullopt;
        }
        return check;
    }

    bool expect_into(NodeId node, tag::TagType type, IdentityCheck& check) {
        std::optional<ExpectedValue> value = expected_of(node, type);
        if (!value) {
            return false;
        }
        check.values.push_back(std::move(*value));
        return true;
    }

    // A value a check or a rule compares with, in the point's type.
    std::optional<ExpectedValue> expected_of(NodeId node, tag::TagType type) {
        if (type == tag::TagType::STRING &&
            document().kind(node) == NodeKind::SCALAR) {
            return ExpectedValue{.type = type,
                                 .text = std::string(document().text(node))};
        }
        if (type == tag::TagType::STRING) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "the value is not a text");
            return std::nullopt;
        }
        const std::optional<TagValue> value = reader_->value_at(node, type);
        if (!value) {
            return std::nullopt;
        }
        return ExpectedValue{.type = type,
                             .b = value->b,
                             .i = value->i,
                             .u = value->u,
                             .f = value->f};
    }

    // `good_when`: a value, a list, or `{ field, equals }`.
    bool good_when(NodeId item, HealthRule& rule) {
        const std::optional<NodeId> node = reader_->child(item, "good_when");
        if (!node) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                            "a health rule has no good_when");
            return false;
        }
        std::optional<NodeId> values = node;
        if (document().kind(*node) == NodeKind::MAP) {
            if (!field(*node, rule.has_field, rule.lo, rule.hi)) {
                return false;
            }
            values = reader_->child(*node, "equals");
            if (!values) {
                reader_->refuse(FRAMEWORK_REFUSAL_MISSING, *node,
                                "`good_when` with a field needs `equals`");
                return false;
            }
        }
        std::vector<NodeId> listed;
        if (document().kind(*values) == NodeKind::SEQUENCE) {
            const std::span<const NodeId> items = document().items(*values);
            listed.assign(items.begin(), items.end());
        } else {
            listed.push_back(*values);
        }
        for (const NodeId value : listed) {
            const Result<std::int64_t> read = conf::to_int64(document(), value);
            if (!read.ok()) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, value,
                                "a good_when value is not an integer");
                return false;
            }
            rule.good.push_back(read.value());
        }
        std::sort(rule.good.begin(), rule.good.end());
        rule.good.erase(std::unique(rule.good.begin(), rule.good.end()),
                        rule.good.end());
        return true;
    }

    // The points of one health rule (4.9), as validation resolves them
    // (D-204): `all`, or the places in `by_name_` of the points it names,
    // each once.
    struct RuleScope {
        bool all = false;
        std::vector<std::size_t> places;
    };

    // Resolves and counts each rule's points, as validation does (D-204):
    // `all` once per rule beside a count per point, so that it costs O(1).
    // Past MAX_HEALTH_RULES_PER_POINT rules on one point, CF-617 at the
    // `applies_to` of the rule one too many, for the first such point by
    // name, and nothing is placed. A rule refused otherwise has no scope.
    std::optional<std::vector<std::optional<RuleScope>>> resolve_all(
        std::span<const NodeId> rules) {
        std::vector<std::size_t> named(by_name_.size(), 0);
        std::vector<std::size_t> last_rule(by_name_.size(), 0);
        std::size_t all_rules = 0;
        std::size_t most_named = 0;
        std::vector<std::optional<RuleScope>> scopes;
        scopes.reserve(rules.size());
        for (std::size_t number = 1; number <= rules.size(); ++number) {
            const NodeId item = rules[number - 1];
            std::optional<RuleScope> scope = resolve(item, number, last_rule);
            if (scope) {
                if (scope->all) {
                    ++all_rules;
                }
                for (const std::size_t place : scope->places) {
                    most_named = std::max(most_named, ++named[place]);
                }
                if (all_rules + most_named > conf::MAX_HEALTH_RULES_PER_POINT) {
                    too_many_rules(item, named, all_rules);
                    return std::nullopt;
                }
            }
            scopes.push_back(std::move(scope));
        }
        return scopes;
    }

    // CF-617 at the rule's `applies_to`, naming the first point by name
    // that more than MAX_HEALTH_RULES_PER_POINT rules apply to.
    void too_many_rules(NodeId item, std::span<const std::size_t> named,
                        std::size_t all_rules) {
        const NodeId place_at =
            reader_->child(item, "applies_to").value_or(item);
        for (std::size_t place = 0; place < named.size(); ++place) {
            if (all_rules + named[place] > conf::MAX_HEALTH_RULES_PER_POINT) {
                reader_->refuse(
                    FRAMEWORK_REFUSAL_VALUE, place_at,
                    "point \"" + std::string(by_name_[place]) +
                        "\": more than " +
                        std::to_string(conf::MAX_HEALTH_RULES_PER_POINT) +
                        " health rules apply to it (CF-617)");
                return;
            }
        }
    }

    // `applies_to` (4.9), required: `all`, or point names and name
    // patterns (2.5), resolved as validation resolves them (D-204): a name
    // is one look-up; a pattern is matched once per device, against the
    // names with its literal prefix (`match_sorted_names`), within the
    // compile's budget of matching work (D-120: past it, CF-113 once); a
    // pattern given again, in this rule or another, is the memo's, and
    // none is matched once the rule has every point. `last_rule` holds, for
    // each place, the number of the last rule that took it.
    std::optional<RuleScope> resolve(NodeId item, std::size_t number,
                                     std::vector<std::size_t>& last_rule) {
        const std::optional<NodeId> node = reader_->child(item, "applies_to");
        if (!node) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                            "a health rule has no applies_to");
            return std::nullopt;
        }
        RuleScope scope;
        const NodeKind kind = document().kind(*node);
        if (kind == NodeKind::SCALAR && document().text(*node) == "all") {
            scope.all = true;
            return scope;
        }
        if (kind != NodeKind::SEQUENCE) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                            "`applies_to` is `all` or a list of names");
            return std::nullopt;
        }
        const auto take = [&](std::size_t place) {
            if (last_rule[place] != number) {
                last_rule[place] = number;
                scope.places.push_back(place);
            }
        };
        for (const NodeId entry : document().items(*node)) {
            if (document().kind(entry) != NodeKind::SCALAR) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, entry,
                                "an `applies_to` entry is not a name");
                return std::nullopt;
            }
            const std::string_view text = document().text(entry);
            if (!conf::is_name_pattern(text)) {
                const std::optional<std::uint32_t> index = point_index(entry);
                if (!index) {
                    return std::nullopt;
                }
                if (*index < place_of_.size()) {
                    take(place_of_[*index]);
                }
                continue;
            }
            if (scope.places.size() == by_name_.size()) {
                continue;  // nothing left to add
            }
            const std::vector<std::size_t>* matched = match(entry, text);
            if (matched == nullptr) {
                return std::nullopt;
            }
            for (const std::size_t place : *matched) {
                take(place);
            }
        }
        return scope;
    }

    // The places `pattern` matches, matched once per device (`matched_`).
    // None when it matches no point (CF-311 at validation; here refused
    // again) or the budget runs out first (CF-113 once).
    const std::vector<std::size_t>* match(NodeId entry,
                                          std::string_view pattern) {
        const auto known = matched_.find(pattern);
        if (known != matched_.end()) {
            return &known->second;
        }
        if (context_->over_budget) {
            return nullptr;
        }
        std::optional<std::vector<std::size_t>> found =
            conf::match_sorted_names(pattern, by_name_, context_->pattern_work,
                                     context_->max_pattern_work);
        if (!found) {
            context_->over_budget = true;
            // Validation's CF-113 (CS 1.3), given as the framework's
            // CF-641 with CF-113's text: a check writes only codes of its
            // range, 641 to 699 (13.1), and the start writes what the
            // check writes (the review of PR 260).
            reader_->refuse(
                FRAMEWORK_REFUSAL_VALUE, entry,
                "CF-113: the pattern matching of health rules exceeds its "
                "limit of " +
                    std::to_string(context_->max_pattern_work) + " units");
            return nullptr;
        }
        if (found->empty()) {
            reader_->refuse(
                FRAMEWORK_REFUSAL_TARGET, entry,
                "pattern \"" + std::string(pattern) + "\" matches no point");
            return nullptr;
        }
        return &matched_.emplace(pattern, *std::move(found)).first->second;
    }

    // A health rule read once: its node, health point, place among the
    // device's rules and the points it applies to. The rules are read in
    // order and kept only together, so a rule's `number` is also its place
    // in the list of parsed rules.
    struct ParsedRule {
        NodeId item;
        std::uint32_t health_point = 0;
        std::uint16_t number = 0;
        const RuleScope* scope = nullptr;
    };

    // Reads health rule `item` into the device's rules; nothing on a
    // refusal.
    void parse_rule(NodeId item, const RuleScope& scope,
                    std::vector<ParsedRule>& parsed) {
        const std::optional<NodeId> named = reader_->child(item, "point");
        const std::optional<std::uint32_t> index =
            named ? point_index(*named) : std::nullopt;
        if (!index) {
            if (!named) {
                reader_->refuse(FRAMEWORK_REFUSAL_MISSING, item,
                                "a health rule names no point");
            }
            return;
        }
        HealthRule rule;
        rule.comm_fail = reader_->boolean(item, "comm_fail", false);
        if (!good_when(item, rule)) {
            return;
        }
        // Fewer than MAX_HEALTH_RULES_PER_DEVICE rules (health()).
        parsed.push_back(ParsedRule{
            .item = item,
            .health_point = *index,
            .number = static_cast<std::uint16_t>(device_->health->rules.size()),
            .scope = &scope});
        device_->health->rules.push_back(std::move(rule));
    }

    // Calls `use(target)` for each point of `scope` that is no health
    // point; stops at the first false. The order does not matter: each
    // point's uses are in the order of the rules (place_uses).
    template <typename Use>
    bool each_target(const RuleScope& scope,
                     const std::vector<bool>& health_points, Use use) {
        const auto each = [&](std::uint32_t target) {
            return health_points[target] || use(target);
        };
        if (scope.all) {
            return std::ranges::all_of(
                std::views::iota(std::uint32_t{0},
                                 static_cast<std::uint32_t>(point_at_.size())),
                each);
        }
        return std::ranges::all_of(scope.places, [&](std::size_t place) {
            return each(point_at_[place]);
        });
    }

    // The uses of the rules, in one block on the device, point after point
    // and on each point in the order of the rules, with each health point
    // a companion of the points its rule applies to. Counted first, and
    // the companions added point by point with one allocation each, so
    // that the worst valid tree stays within the check mode's memory (the
    // review of PR 248).
    void place_uses(const std::vector<ParsedRule>& parsed,
                    const std::vector<bool>& health_points) {
        const std::size_t points = point_at_.size();
        std::vector<std::uint32_t> count(points, 0);
        for (const ParsedRule& rule : parsed) {
            each_target(*rule.scope, health_points, [&](std::uint32_t target) {
                ++count[target];
                return true;
            });
        }
        std::vector<std::uint32_t> next(points, 0);
        std::size_t total = 0;
        for (std::size_t target = 0; target < points; ++target) {
            next[target] = static_cast<std::uint32_t>(total);
            total += count[target];
        }
        std::vector<HealthUse>& uses = device_->health->uses;
        uses.assign(total, HealthUse{});
        for (const ParsedRule& rule : parsed) {
            each_target(*rule.scope, health_points, [&](std::uint32_t target) {
                uses[next[target]++] = HealthUse(rule.number, 0);
                return true;
            });
        }
        // `next` now holds where each point's uses end.
        const std::span<HealthUse> all_uses = uses;
        for (std::size_t target = 0; target < points; ++target) {
            const std::uint32_t first = next[target] - count[target];
            PointRules& rules = device_->points[target].rules;
            if (!companions_of(parsed, all_uses.subspan(first, count[target]),
                               rules)) {
                return;
            }
            // At most MAX_HEALTH_RULES_PER_POINT (CF-617, resolve_all).
            rules.health =
                PointHealth{.table = device_->health.get(),
                            .first = first,
                            .count = static_cast<std::uint8_t>(count[target])};
        }
    }

    // Gives each of a point's uses `mine` the slot of its rule's health
    // point, adding the health points the point lacks in one allocation.
    bool companions_of(const std::vector<ParsedRule>& parsed,
                       std::span<HealthUse> mine, PointRules& rules) {
        const auto health_point = [&](std::size_t place) {
            return parsed[mine[place].rule()].health_point;
        };
        std::size_t added = 0;
        for (std::size_t place = 0; place < mine.size(); ++place) {
            const std::uint32_t wanted = health_point(place);
            const bool earlier =
                std::ranges::find(rules.companions, wanted) !=
                    rules.companions.end() ||
                std::ranges::any_of(mine.first(place), [&](HealthUse use) {
                    return parsed[use.rule()].health_point == wanted;
                });
            added += earlier ? 0 : 1;
        }
        rules.companions.reserve(rules.companions.size() + added);
        for (HealthUse& use : mine) {
            const ParsedRule& rule = parsed[use.rule()];
            const std::optional<CompanionSlot> companion =
                slot(rule.item, rules, rule.health_point);
            if (!companion) {
                return false;
            }
            use = HealthUse(rule.number, *companion);
        }
        return true;
    }

    static std::optional<tag::TagType> value_type_of(std::string_view text) {
        if (text == "bool") {
            return tag::TagType::BOOL;
        }
        if (text == "int64") {
            return tag::TagType::INT64;
        }
        if (text == "uint64") {
            return tag::TagType::UINT64;
        }
        if (text == "float64") {
            return tag::TagType::FLOAT64;
        }
        if (text == "string") {
            return tag::TagType::STRING;
        }
        return std::nullopt;
    }

    Reader* reader_;
    NodeId device_node_;
    CompiledDevice* device_;
    RulesContext* context_;
    Names names_;
    // The companions of the point `slots_of_`, by device index, once it has
    // more than SEARCHED_COMPANIONS (known_slot).
    const PointRules* slots_of_ = nullptr;
    std::unordered_map<std::uint32_t, CompanionSlot> slot_at_;
    // The file's point names in validation's order (by name), the point at
    // each place, and each point's place.
    std::vector<std::string_view> by_name_;
    std::vector<std::uint32_t> point_at_;
    std::vector<std::size_t> place_of_;
    // The places each pattern of the device's health rules matches (D-204):
    // one compiler per device, so the memo is the device's.
    std::map<std::string_view, std::vector<std::size_t>, std::less<>> matched_;
    DeviceTimeRule device_time_{};
};

// The time rule of each point's `source_time_from` companion is the
// companion's own, its address's `device_time` included (D-245): set once
// every point has its rules.
void companion_times(CompiledDevice& device) {
    for (CompiledPoint& point : device.points) {
        PointRules& rules = point.rules;
        if (!rules.time_companion ||
            *rules.time_companion >= rules.companions.size()) {
            continue;
        }
        const std::uint32_t index = rules.companions[*rules.time_companion];
        if (index < device.points.size()) {
            rules.companion_time = device.points[index].rules.device_time;
        }
    }
}

}  // namespace

// A point that is its own companion, or a ring of companions (A takes its
// exponent from B, B its quality from A): refused at a point of the ring,
// the one the walk meets twice, naming the point that closes the ring.
// Each ring is reported, in the order of the file. Sample processing
// needs each companion's value before the point's.
void check_companion_rings(Reader& reader, std::span<const NodeId> nodes,
                           const CompiledDevice& device) {
    enum class Mark : std::uint8_t { NEW, OPEN, DONE };
    // A large container (D-240): 1 B a point, so a device of 65,536 points
    // makes exactly 64 KiB, which the counted drivers' guard found on the
    // heap when the threshold came down to 64 KiB (#485).
    LargeVector<Mark> marks(device.points.size(), Mark::NEW);
    // Iterative depth-first walk: (point, next companion to visit).
    std::vector<std::pair<std::size_t, std::size_t>> stack;
    for (std::size_t start = 0; start < nodes.size(); ++start) {
        if (marks[start] != Mark::NEW) {
            continue;
        }
        stack.emplace_back(start, 0);
        marks[start] = Mark::OPEN;
        while (!stack.empty()) {
            auto& [point, next] = stack.back();
            const std::vector<std::uint32_t>& companions =
                device.points[point].rules.companions;
            if (next == companions.size()) {
                marks[point] = Mark::DONE;
                stack.pop_back();
                continue;
            }
            const std::size_t target = companions[next++];
            if (target >= marks.size() || marks[target] == Mark::DONE) {
                continue;
            }
            if (marks[target] == Mark::OPEN) {
                // `target` is open, so it is on the walk's path and in the
                // ring (A -> B -> C -> B is refused at B, not at A), and
                // `point` names it: the partner. Every ring is reported;
                // the walk goes on past it.
                const std::size_t member =
                    target < nodes.size() ? target : start;
                reader.refuse(FRAMEWORK_REFUSAL_VALUE, nodes[member],
                              "point " + device.points[member].name +
                                  ": its companions form a ring with "
                                  "point " +
                                  device.points[point].name);
                continue;
            }
            marks[target] = Mark::OPEN;
            stack.emplace_back(target, 0);
        }
    }
}

void compile_device_rules(Reader& reader, NodeId node, CompiledDevice& device,
                          RulesContext& context) {
    // The device's points are the file's, then one per identity check on
    // an address (add_identity_points). Any other count is refused, never
    // compiled in part: a rule must not be skipped silently.
    const std::size_t file_points = reader.items(node, "points").size();
    const std::span<const NodeId> checks = reader.items(node, "identify");
    const auto addresses = static_cast<std::size_t>(
        std::ranges::count_if(checks, [&reader](NodeId check) {
            return reader.child(check, "address").has_value();
        }));
    if (device.points.size() != file_points + addresses) {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, node,
                      "the protocol changed the device's points");
        return;
    }
    RulesCompiler rules(reader, node, device, context);
    rules.device_time();
    // A large container, reserved whole (D-240).
    LargeVector<NodeId> nodes;
    nodes.reserve(reader.items(node, "points").size());
    std::size_t index = 0;
    for (const NodeId point : reader.items(node, "points")) {
        nodes.push_back(point);
        rules.point(point, device.points[index++]);
    }
    for (; index < device.points.size(); ++index) {
        rules.synthesized(device.points[index]);
    }
    companion_times(device);
    rules.identify(file_points);
    rules.restart();
    rules.health(file_points);
    if (!reader.ok()) {
        return;
    }
    check_companion_rings(reader, nodes, device);
    // What sample processing would refuse (validate_point_rules) is
    // refused here, at the point (CF-504, CF-517 and the references).
    index = 0;
    for (const NodeId point : reader.items(node, "points")) {
        const Status valid = validate_point_rules(device.points[index++].rules);
        if (!valid.ok()) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, point,
                          "point " + device.points[index - 1].name + ": " +
                              std::string(valid.message()));
        }
    }
}

}  // namespace scada::driver::detail
