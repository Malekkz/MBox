// Stage 5 on merged points (decision D-115). Each check reads the point as
// expansion left it, so a key a template gave and one an override gave count
// alike; every error is placed by `expanded_diagnostic`, at the instance for
// a key a template wrote.

#include "merged_points.h"

#include "grouped_errors.h"
#include "point_types.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/rules.h"
#include "scada/conf/scalar.h"
#include "scada/conf/schema.h"
#include "scada/conf/tree.h"
#include "scada/conf/types.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {

namespace {

constexpr std::uint16_t CF_MISSING_KEY = 202;
constexpr std::uint16_t CF_OUT_OF_RANGE = 204;
constexpr std::uint16_t CF_NO_SUCH = 310;
constexpr std::uint16_t CF_VALUE_TYPE = 504;
constexpr std::uint16_t CF_SCALING_RANGE = 516;
constexpr std::uint16_t CF_INTEGER_SCALING = 517;

constexpr std::uint64_t INT64_MAGNITUDE = std::uint64_t{1} << 63;
constexpr std::uint64_t UINT64_TOP = ~std::uint64_t{0};
constexpr std::uint64_t MAX_BIT_WIDTH = 64;
constexpr std::uint64_t MOD10K_BASE = 10000;
// The results of computed values kept, so that a value met at many
// instances is checked once (D-115).
constexpr std::size_t MAX_CHECKED_VALUES = 65536;

// An integer as a sign and a magnitude of up to 64 bits, enough for every
// raw value; `overflow` is set when a result needs more, which no value type
// holds.
struct Wide {
    bool negative = false;
    std::uint64_t magnitude = 0;
    bool overflow = false;
};

Wide wide(std::int64_t value) noexcept {
    if (value >= 0) {
        return Wide{.negative = false,
                    .magnitude = static_cast<std::uint64_t>(value),
                    .overflow = false};
    }
    // -(value + 1) + 1 avoids negating INT64_MIN.
    return Wide{.negative = true,
                .magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1,
                .overflow = false};
}

Wide times(const Wide& lhs, const Wide& rhs) noexcept {
    Wide out{.negative = lhs.negative != rhs.negative,
             .magnitude = 0,
             .overflow = lhs.overflow || rhs.overflow};
    if (lhs.magnitude != 0 && rhs.magnitude > UINT64_TOP / lhs.magnitude) {
        out.overflow = true;
        return out;
    }
    out.magnitude = lhs.magnitude * rhs.magnitude;
    out.negative = out.negative && out.magnitude != 0;
    return out;
}

Wide plus(const Wide& lhs, const Wide& rhs) noexcept {
    Wide out{.negative = lhs.negative,
             .magnitude = 0,
             .overflow = lhs.overflow || rhs.overflow};
    if (lhs.negative == rhs.negative) {
        if (rhs.magnitude > UINT64_TOP - lhs.magnitude) {
            out.overflow = true;
            return out;
        }
        out.magnitude = lhs.magnitude + rhs.magnitude;
    } else if (lhs.magnitude >= rhs.magnitude) {
        out.magnitude = lhs.magnitude - rhs.magnitude;
    } else {
        out.negative = rhs.negative;
        out.magnitude = rhs.magnitude - lhs.magnitude;
    }
    out.negative = out.negative && out.magnitude != 0;
    return out;
}

bool fits(const Wide& value, std::string_view type) noexcept {
    if (value.overflow) {
        return false;
    }
    if (type == "uint64") {
        return !value.negative;
    }
    return value.negative ? value.magnitude <= INT64_MAGNITUDE
                          : value.magnitude < INT64_MAGNITUDE;
}

// The lowest and highest raw value of an integer raw type; nothing for
// another type.
std::optional<std::pair<Wide, Wide>> raw_range(std::string_view raw,
                                               std::uint64_t mod10k_count) {
    struct Range {
        std::string_view name;
        std::int64_t low;
        std::uint64_t high;
    };
    static constexpr std::array<Range, 9> RANGES = {{
        {"bool", 0, 1},
        {"int8", -128, 127},
        {"uint8", 0, 255},
        {"int16", -32768, 32767},
        {"uint16", 0, 65535},
        {"int32", -2147483648, 2147483647},
        {"uint32", 0, 4294967295},
        {"int64", std::numeric_limits<std::int64_t>::min(),
         std::numeric_limits<std::int64_t>::max()},
        {"uint64", 0, UINT64_TOP},
    }};
    for (const Range& range : RANGES) {
        if (range.name == raw) {
            return std::pair{wide(range.low), Wide{.negative = false,
                                                   .magnitude = range.high,
                                                   .overflow = false}};
        }
    }
    if (raw == "mod10k") {
        // `count` is 2 to 4 (A.2, stage 3); bounded here too, so that the
        // loop never runs past 10^16 (S6 of the review of #149).
        constexpr std::uint64_t MAX_MOD10K_COUNT = 4;
        std::uint64_t high = 1;
        for (std::uint64_t i = 0; i < std::min(mod10k_count, MAX_MOD10K_COUNT);
             ++i) {
            high *= MOD10K_BASE;
        }
        return std::pair{
            wide(0),
            Wide{.negative = false, .magnitude = high - 1, .overflow = false}};
    }
    return std::nullopt;
}

bool is_signed(std::string_view raw) noexcept {
    return raw.starts_with("int");
}

class Checker {
public:
    Checker(const ExpandedTree& tree, std::span<const CheckedFile> files,
            Diagnostics& diagnostics, const SchemaSet& schemas)
        : schemas_(&schemas),
          tree_(&tree),
          document_(&tree.document),
          diagnostics_(&diagnostics),
          any_computed_(!tree.computed.empty()),
          grouped_(MAX_KEPT_ERRORS) {
        // One flag per node: a lookup for every scalar walked, at the cost
        // of a byte per node (#342, D-267).
        computed_.assign(tree.document.size(), 0);
        for (const NodeId node : tree.computed) {
            if (node < computed_.size()) {
                computed_[node] = 1;
            }
        }
        for (const CheckedFile& file : files) {
            if (file.source->path_class.type != FileType::ENUMS) {
                continue;
            }
            const Document& enums = *file.document;
            const std::optional<NodeId> map =
                enums.kind(enums.root()) == NodeKind::MAP
                    ? enums.find(enums.root(), "enums")
                    : std::nullopt;
            if (map && enums.kind(*map) == NodeKind::MAP) {
                for (const Entry& entry : enums.entries(*map)) {
                    global_enums_.emplace(enums.text(entry.key));
                }
            }
        }
    }

    // Fails with INTERNAL when a computed value's key has no rule in its
    // protocol's schema, a defect of this software.
    [[nodiscard]] Status run() {
        const NodeId channels =
            child(document_->root(), "channels").value_or(0);
        for (const NodeId channel : document_->items(channels)) {
            protocol_ = text_of(channel, "protocol");
            backend_.clear();
            if (const std::optional<NodeId> written =
                    child(channel, "channel")) {
                backend_ = text_of(*written, "backend");
            }
            const std::optional<NodeId> devices = child(channel, "devices");
            if (!devices) {
                continue;
            }
            for (const NodeId device : document_->items(*devices)) {
                check_device(device);
                if (!status_.ok()) {
                    return status_;
                }
            }
        }
        grouped_.flush(*diagnostics_);
        return status_;
    }

    // The points walked so far, for the tests (TestStageWork).
    [[nodiscard]] std::size_t points_checked() const noexcept {
        return points_checked_;
    }

private:
    // --- Reading the tree ---------------------------------------------------

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    [[nodiscard]] std::optional<NodeId> child_map(NodeId map,
                                                  std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::MAP) {
            return std::nullopt;
        }
        return node;
    }

    [[nodiscard]] std::string text_of(NodeId map, std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SCALAR) {
            return {};
        }
        return std::string(document_->text(*node));
    }

    void error(std::uint16_t code, NodeId node, std::string message) {
        report(expanded_diagnostic(*tree_, code, node, std::move(message),
                                   detail()),
               node);
    }

    // True if `node`, or a key or value below it, was written in its
    // instance's own file (an override, an instance point): an error placed
    // there is that instance's own, never one cause with a template's (item
    // 1 of the delta review of #149).
    [[nodiscard]] bool has_own_part(NodeId node) const {
        return written_in_instance(*tree_, node);
    }

    // The note's detail: the point, or the device's own key (S2 of the
    // review of #149).
    [[nodiscard]] std::string detail() const {
        return point_name_.empty() ? device_key_ : "point " + point_name_;
    }

    // One cause met at many instances is one error (M6 of the review of
    // #149, D-114): its key is the message without the instance's name.
    void report(Diagnostic diagnostic, NodeId placed) {
        // The instance is named as `"<device>.<point>"`, or as `"<device>"`
        // for its own keys (item 3 of the delta review of #149).
        const std::string key =
            instance_free_key(diagnostic.message, device_name_);
        grouped_.add(std::move(diagnostic), key, device_name_, *diagnostics_,
                     !has_own_part(placed));
    }

    // The tag in a message, whole (S2 of the review of #149): a tag is at
    // most 127 bytes of the name grammar.
    [[nodiscard]] std::string quoted_tag() const { return "\"" + tag_ + "\""; }

    // CF-202 for each of `keys` that `map` lacks.
    void need(NodeId map, std::string_view object,
              std::initializer_list<std::string_view> keys) {
        for (const std::string_view key : keys) {
            if (!child(map, key)) {
                error(CF_MISSING_KEY, map,
                      std::string(object) + " of " + quoted_tag() + " needs " +
                          std::string(key));
            }
        }
    }

    // --- A device and its points -------------------------------------------

    void check_device(NodeId device) {
        device_name_ = text_of(device, "name");
        device_enums_.clear();
        if (const std::optional<NodeId> enums = child_map(device, "enums")) {
            for (const Entry& entry : document_->entries(*enums)) {
                device_enums_.emplace(document_->text(entry.key));
            }
        }
        point_name_.clear();
        tag_ = device_name_;
        if (const std::optional<NodeId> time =
                child_map(device, "device_time")) {
            // The note names the device's key (item 3 of the delta review
            // of #149).
            device_key_ = "device_time";
            check_device_time(*time);
            device_key_.clear();
        }
        check_device_computed(device);
        const std::optional<NodeId> points = child(device, "points");
        if (!points) {
            return;
        }
        for (const NodeId point : document_->items(*points)) {
            if (document_->kind(point) != NodeKind::MAP) {
                continue;
            }
            ++points_checked_;
            point_name_ = text_of(point, "name");
            tag_ = device_name_ + "." + point_name_;
            // A point whose computed value is wrong gets no further check,
            // which would read the wrong value (M5 of the review of #149).
            if (check_point_computed(point)) {
                check_point(point);
            }
            if (!status_.ok()) {
                return;
            }
        }
        point_name_.clear();
    }

    // --- CF-2xx: the values computed at expansion --------------------------

    // Each value computed from a configuration expression is checked
    // against its key's rules in the protocol's schema, as stage 3 checks a
    // value written there (D-115): `register: "base + 70000"` is the CF-204
    // that `register: 70000` is. The key is named from its point, or from
    // the device for its own keys.
    void check_device_computed(NodeId device) {
        if (!any_computed_) {
            return;
        }
        std::vector<std::string_view> steps;
        std::string label;
        for (const Entry& entry : document_->entries(device)) {
            const std::string_view key = document_->text(entry.key);
            if (key == "points" || key == "name") {
                continue;
            }
            steps.assign(1, key);
            device_key_ = std::string(key);
            label.assign(key);
            walk_computed(entry.value, steps, label);
        }
        device_key_.clear();
    }

    // The computed values of a point; false if one is wrong. A point's
    // name was checked as stage 4 made it (CF-212, S3 of the review of
    // #149).
    bool check_point_computed(NodeId point) {
        if (!any_computed_) {
            return true;
        }
        computed_failed_ = false;
        std::vector<std::string_view> steps;
        std::string label;
        for (const Entry& member : document_->entries(point)) {
            const std::string_view name = document_->text(member.key);
            if (name == "name") {
                continue;
            }
            steps.assign({"points", "[]", name});
            label.assign(name);
            walk_computed(member.value, steps, label);
        }
        return !computed_failed_;
    }

    [[nodiscard]] bool is_computed(NodeId node) const {
        return node < computed_.size() && computed_[node] != 0;
    }

    // `steps` are the schema path of `node`, views of the document's keys;
    // `label` is its name in a diagnostic, one buffer that each level
    // extends and restores, so that walking allocates only as the buffer
    // grows (#342, D-267).
    // NOLINTNEXTLINE(misc-no-recursion): bounded by the nesting limit of 32
    void walk_computed(NodeId node, std::vector<std::string_view>& steps,
                       std::string& label) {
        if (!status_.ok()) {
            return;
        }
        switch (document_->kind(node)) {
            case NodeKind::SCALAR:
                if (is_computed(node)) {
                    check_value(node, steps, label);
                }
                return;
            case NodeKind::MAP:
                for (const Entry& entry : document_->entries(node)) {
                    const std::string_view key = document_->text(entry.key);
                    const std::size_t length = label.size();
                    label += '.';
                    label += key;
                    steps.push_back(key);
                    walk_computed(entry.value, steps, label);
                    steps.pop_back();
                    label.resize(length);
                }
                return;
            case NodeKind::SEQUENCE: {
                std::size_t index = 0;
                steps.emplace_back("[]");
                const bool failed_before = computed_failed_;
                computed_failed_ = false;
                bool computed = false;
                for (const NodeId item : document_->items(node)) {
                    computed = computed || is_computed(item);
                    const std::size_t length = label.size();
                    label += '[';
                    label += std::to_string(index);
                    label += ']';
                    walk_computed(item, steps, label);
                    label.resize(length);
                    ++index;
                }
                steps.pop_back();
                // A computed item is checked with the rule of the whole
                // value, the order of a bit field's ends (M3 of the review
                // of #149).
                if (computed && !computed_failed_ && steps.back() == "field") {
                    check_field_order(node, label);
                }
                computed_failed_ = computed_failed_ || failed_before;
                return;
            }
        }
    }

    void check_field_order(NodeId field, const std::string& label) {
        if (std::optional<std::string> message =
                bit_field_order_error(*document_, tree_->types, field, label)) {
            computed_failed_ = true;
            report(expanded_diagnostic(*tree_, CF_OUT_OF_RANGE,
                                       document_->items(field)[0],
                                       std::move(*message), detail()),
                   field);
        }
    }

    // The rules of a key, found once per protocol and path: a device's own
    // key in its protocol's `device`, a template key of it (`health`, M7 of
    // the review of #149) in its protocol's `template`.
    const KeyRules* rules_for(std::span<const std::string_view> steps) {
        std::string key = protocol_;
        for (const std::string_view step : steps) {
            key += '/';
            key += step;
        }
        if (const auto found = key_rules_.find(key);
            found != key_rules_.end()) {
            return &found->second;
        }
        const SchemaSet& schemas = *schemas_;
        const std::vector<std::string> path(steps.begin(), steps.end());
        Result<KeyRules> rules =
            schemas.key_rules(protocol_ + ".schema.json#/$defs/device", path);
        if (!rules.ok()) {
            rules = schemas.key_rules(
                protocol_ + ".schema.json#/$defs/template", path);
        }
        if (!rules.ok()) {
            status_ = rules.status();
            return nullptr;
        }
        return &key_rules_.emplace(std::move(key), std::move(rules).value())
                    .first->second;
    }

    void check_value(NodeId node, std::span<const std::string_view> steps,
                     const std::string& label) {
        const KeyRules* rules = rules_for(steps);
        if (rules == nullptr) {
            return;
        }
        // A value met again at the same key is not checked again (the same
        // register at every instance); the results kept are bounded.
        const std::string_view text = document_->text(node);
        // The key starts with the protocol: one path may have other rules
        // in another protocol's schema (item 2 of the delta review of #149).
        std::string seen = protocol_;
        seen += '\0';
        for (const std::string_view step : steps) {
            seen += step;
            seen += '/';
        }
        seen += '\0';
        seen += text;
        seen += '\0';
        seen += label;
        auto result = checked_.find(seen);
        if (result == checked_.end()) {
            Result<std::vector<ValueError>> errors =
                schemas_->check_value(*rules, text, label);
            if (!errors.ok()) {
                status_ = errors.status();
                return;
            }
            if (checked_.size() >= MAX_CHECKED_VALUES) {
                checked_.clear();
            }
            result =
                checked_.emplace(std::move(seen), std::move(errors).value())
                    .first;
        }
        for (const ValueError& error : result->second) {
            computed_failed_ = true;
            report(expanded_diagnostic(*tree_, error.code, node, error.message,
                                       detail()),
                   node);
        }
    }

    // The scale and value-type checks hold for every protocol's point (M2
    // of the review of #149: 4.7 has no protocol condition); those that need
    // the raw type are a Modbus point's, the one protocol whose address
    // names a raw type.
    void check_point(NodeId point) {
        check_completeness(point);
        check_enumeration(point);
        if (!check_code_value_type(point)) {
            return;
        }
        const std::optional<NodeId> address = child_map(point, "address");
        std::string raw;
        std::string value_type = text_of(point, "value_type");
        if (protocol_ == "modbus" && address) {
            raw = raw_type_of(*address);
            value_type = value_type_of(point, raw);
            if (!check_value_type(point, raw, value_type)) {
                return;
            }
        }
        if (value_type != "int64" && value_type != "uint64") {
            return;
        }
        if (check_integer_scaling(point, value_type, raw) && !raw.empty() &&
            address) {
            check_scaling_range(point, *address, raw, value_type);
        }
    }

    // An enumeration named in a template resolves over the instance's
    // chain (merged into the device's `enums`), then `enums.yaml`.
    void check_enumeration(NodeId point) {
        const std::optional<NodeId> name = child(point, "enum");
        if (!name || document_->kind(*name) != NodeKind::SCALAR) {
            return;
        }
        const std::string_view text = document_->text(*name);
        if (device_enums_.contains(text) || global_enums_.contains(text)) {
            return;
        }
        const Diagnostic diagnostic = expanded_diagnostic(
            *tree_, CF_NO_SUCH, *name,
            "enumeration " + quote_text(text) + " does not exist",
            "point " + point_name_);
        // Only a name a template wrote: the instance's own names are the
        // reference check's.
        if (!diagnostic.notes.empty()) {
            report(diagnostic, *name);
        }
    }

    // --- CF-202: what the merged maps still lack ---------------------------

    void check_completeness(NodeId point) {
        if (const std::optional<NodeId> exponent =
                child_map(point, "exponent_from")) {
            need(*exponent, "exponent_from", {"point", "direction"});
        }
        if (const std::optional<NodeId> bits = child_map(point, "bits")) {
            for (const Entry& entry : document_->entries(*bits)) {
                if (document_->kind(entry.value) == NodeKind::MAP) {
                    need(entry.value,
                         "bit " + std::string(document_->text(entry.key)),
                         {"name"});
                }
            }
        }
        if (const std::optional<NodeId> invalid =
                child_map(point, "on_invalid")) {
            need(*invalid, "on_invalid", {"substitute"});
        }
        if (const std::optional<NodeId> time =
                child_map(point, "device_time")) {
            check_device_time(*time);
        }
        const std::optional<NodeId> address = child_map(point, "address");
        if (!address) {
            return;
        }
        if (const std::optional<NodeId> time =
                child_map(*address, "device_time")) {
            check_device_time(*time);
        }
        if (protocol_ == "modbus") {
            check_modbus_address(point, *address);
        } else if (protocol_ == "io") {
            check_io_address(point, *address);
        }
    }

    void check_device_time(NodeId time) {
        if (text_of(time, "zone") == "local") {
            need(time, "device_time", {"tz"});
        }
    }

    // Annex A.2: `table` and `register`, unless the point is read from the
    // bits of a double point's shapes (`on`, `off`, `fault`, each with its
    // own), `register` also unless `parts`, or a write-only point that
    // writes `on` and `off`; and what the raw type needs.
    void check_modbus_address(NodeId point, NodeId address) {
        const bool shapes = child(address, "on") || child(address, "off") ||
                            child(address, "fault");
        const bool write_only = text_of(point, "access") == "wo";
        const std::optional<NodeId> write = child_map(address, "write");
        const std::optional<NodeId> write_on =
            write ? child_map(*write, "on") : std::nullopt;
        const std::optional<NodeId> write_off =
            write ? child_map(*write, "off") : std::nullopt;
        if (shapes) {
            // A double point by shapes reads two bits, on and off, and may
            // read a fault bit (A.2): any one shape alone is not complete
            // (M4 of the review of #149).
            need(address, "the address", {"on", "off"});
        } else if (!(write_only && write_on && write_off)) {
            need(address, "the address", {"table"});
        }
        // A write-only point that writes `on` and `off` needs no register of
        // its own when each names its own (A.2, A.5: `{ table, register,
        // value }`).
        if (write_only && write_on && write_off) {
            need(*write_on, "write.on", {"table", "register"});
            need(*write_off, "write.off", {"table", "register"});
        } else if (!shapes && !child(address, "parts")) {
            need(address, "the address", {"register"});
        }
        const std::string raw = text_of(address, "type");
        if (raw == "string" || raw == "bytes") {
            need(address, "the address", {"length"});
        } else if (raw == "mod10k") {
            need(address, "the address", {"count"});
        } else if (raw == "epoch") {
            need(address, "the address", {"width", "resolution"});
        } else if (raw == "datetime") {
            need(address, "the address", {"fields"});
        }
        for (const std::string_view shape : {"on", "off", "fault"}) {
            if (const std::optional<NodeId> part = child_map(address, shape)) {
                need(*part, "address." + std::string(shape),
                     {"table", "register"});
            }
        }
    }

    // Annex B.2: by the channel's backend.
    void check_io_address(NodeId point, NodeId address) {
        if (backend_ == "gpio") {
            need(address, "the address", {"line", "direction"});
            const std::string access = text_of(point, "access");
            if (text_of(address, "direction") == "output" || access == "rw" ||
                access == "wo") {
                need(address, "the address", {"at_start"});
            }
        } else if (backend_ == "iio") {
            need(address, "the address", {"channel"});
        }
        // The simulator needs no key here: a point without `profile` is
        // `constant` 0 (B.3), and a profile without `type` or on an output
        // is CF-665, given by io's `configure` at stage 7 (B.5; D-361).
    }

    // --- Value types ---------------------------------------------------------

    // The raw type of a Modbus address (Annex A.2): one bit is `bool`; the
    // default is `bool` for coils and discrete inputs, `uint16` otherwise.
    [[nodiscard]] std::string raw_type_of(NodeId address) const {
        return modbus_raw_type(*document_, address);
    }

    // CF-504 (4.7, 5.4; #136 c21.2, D-393): an enumeration and a double
    // point are INT64 tags of the device's code, so a written `value_type`
    // is `int64`. The driver's compile refuses another too (CF-641, the
    // backstop). False if refused.
    bool check_code_value_type(NodeId point) {
        const std::optional<NodeId> given = child(point, "value_type");
        if (!given || !is_code(point)) {
            return true;
        }
        const std::string type = text_of(point, "value_type");
        if (type == "int64") {
            return true;
        }
        const std::string_view what = child(point, "enum").has_value()
                                          ? "an enumeration"
                                          : "a double point";
        error(CF_VALUE_TYPE, *given,
              quoted_tag() + ": value_type " + type + " cannot hold " +
                  std::string(what) + "; use int64");
        return false;
    }

    [[nodiscard]] bool is_code(NodeId point) const {
        return child(point, "enum").has_value() ||
               text_of(point, "kind") == "double_point";
    }

    [[nodiscard]] bool is_integer(NodeId node) const {
        return tree_->types.of(node) == ScalarType::INTEGER;
    }

    // The point's value type, given or derived (4.7).
    [[nodiscard]] std::string value_type_of(NodeId point,
                                            const std::string& raw) const {
        return modbus_value_type(*tree_, point, raw);
    }

    // `divide_by: 1` in any written form (`0x1`) is an integer scaling, as
    // stage 3 reads it (M1 of the review of #149).
    [[nodiscard]] bool is_one(NodeId scale, std::string_view key) const {
        const std::optional<NodeId> node = child(scale, key);
        return node && is_integer_one(*document_, tree_->types, *node);
    }

    // How the value type was got, for a message (S2 of the review of #149):
    // empty when `value_type` is written.
    [[nodiscard]] std::string derived_from(NodeId point,
                                           const std::string& raw) const {
        if (child(point, "value_type")) {
            return {};
        }
        if (child(point, "enum")) {
            return " (derived from the enumeration)";
        }
        if (text_of(point, "kind") == "double_point") {
            return " (derived from kind double_point)";
        }
        return raw.empty() ? " (derived)"
                           : " (derived from the raw type " + raw + ")";
    }

    // CF-504 (4.7, D-134): "A value_type that cannot hold the raw type". It
    // is given where 4.7 decides it (S1 of the review of #149, D-115):
    // - a string raw type (`string`, `bytes`) is held by `string` only, and
    //   `string` holds nothing else;
    // - `bool` holds a `bool` raw type only (a bit, a coil);
    // - an integer value type does not hold a floating raw type, unless the
    //   point reads a code (an enumeration, a double point); a counter never
    //   does;
    // - `int64` does not hold `uint64`, nor `uint64` a signed raw type,
    //   without a scaling (`check_scaling_range`).
    // - a device time (`epoch`, `datetime`) is held by `int64` only (D-396).
    // `mod10k` is held as any integer its range fits (`check_scaling_range`),
    // and `float64` on a 64-bit integer is accepted, exact to 2^53 (4.7;
    // D-396). False after a CF-504.
    // validate_point_rules in libscada-driver refuses the string and bool
    // pairs and a counter on a floating raw too, for every protocol; the two
    // must change together (#169).
    bool check_value_type(NodeId point, const std::string& raw,
                          const std::string& type) {
        const std::optional<NodeId> address = child_map(point, "address");
        const NodeId place =
            child(point, "value_type").value_or(address.value_or(point));
        const auto refuse = [&]() {
            error(CF_VALUE_TYPE, place,
                  quoted_tag() + ": value_type " + type +
                      derived_from(point, raw) + " cannot hold " + raw);
            return false;
        };
        const bool text_raw = raw == "string" || raw == "bytes";
        if (text_raw != (type == "string")) {
            return refuse();
        }
        if (type == "bool" && raw != "bool") {
            return refuse();
        }
        // A device time is an INT64 tag of nanoseconds (A.2; #136 c21.9 P5,
        // D-396): the processing writes it into no other type.
        if ((raw == "epoch" || raw == "datetime") && type != "int64") {
            return refuse();
        }
        const bool floating = raw == "float32" || raw == "float64";
        if (floating && (type == "int64" || type == "uint64") &&
            !is_code(point)) {
            return refuse();
        }
        std::optional<NodeId> counter = child_map(point, "counter");
        if (!counter && text_of(point, "kind") == "counter") {
            counter = child(point, "kind");
        }
        if (floating && counter) {
            error(CF_VALUE_TYPE, *counter,
                  quoted_tag() + ": a counter cannot hold " + raw);
            return false;
        }
        return true;
    }

    // CF-517 (4.7): an integer value type takes no `exponent_from`, no
    // decimal `gain` or `offset`, no `divide_by` above 1. True if the
    // scaling is integer.
    bool check_integer_scaling(NodeId point, const std::string& type,
                               const std::string& raw) {
        const std::string derived = derived_from(point, raw);
        const auto refuse = [&](NodeId where) {
            error(CF_INTEGER_SCALING, where,
                  quoted_tag() + ": value_type " + type + derived +
                      " needs an integer scaling; use float64");
        };
        bool integer = true;
        if (const std::optional<NodeId> exponent =
                child(point, "exponent_from")) {
            refuse(*exponent);
            integer = false;
        }
        const std::optional<NodeId> scale = child_map(point, "scale");
        if (!scale) {
            return integer;
        }
        for (const std::string_view key : {"gain", "offset"}) {
            if (const std::optional<NodeId> factor = child(*scale, key);
                factor && !is_integer(*factor)) {
                refuse(*factor);
                integer = false;
            }
        }
        if (const std::optional<NodeId> divide = child(*scale, "divide_by");
            divide && !is_one(*scale, "divide_by")) {
            refuse(*divide);
            integer = false;
        }
        return integer;
    }

    // The raw range of an address: its type's, or that of its bit field.
    [[nodiscard]] std::optional<std::pair<Wide, Wide>> range_of(
        NodeId address, const std::string& raw) const {
        const std::optional<NodeId> field = child(address, "field");
        if (field && document_->items(*field).size() == 2) {
            const std::optional<Integer> low =
                parse_integer(document_->text(document_->items(*field)[0]));
            const std::optional<Integer> high =
                parse_integer(document_->text(document_->items(*field)[1]));
            if (!low || !high || high->magnitude < low->magnitude) {
                return std::nullopt;
            }
            const std::uint64_t width = high->magnitude - low->magnitude + 1;
            if (width >= MAX_BIT_WIDTH) {
                return raw_range(is_signed(raw) ? "int64" : "uint64", 1);
            }
            const std::uint64_t span = std::uint64_t{1} << width;
            if (is_signed(raw)) {
                return std::pair{Wide{.negative = true,
                                      .magnitude = span / 2,
                                      .overflow = false},
                                 Wide{.negative = false,
                                      .magnitude = span / 2 - 1,
                                      .overflow = false}};
            }
            return std::pair{wide(0), Wide{.negative = false,
                                           .magnitude = span - 1,
                                           .overflow = false}};
        }
        const std::optional<Integer> count =
            parse_integer(text_of(address, "count"));
        return raw_range(raw, count ? count->magnitude : 1);
    }

    [[nodiscard]] Wide factor_of(NodeId scale, std::string_view key,
                                 std::int64_t absent) const {
        const std::optional<NodeId> node = child(scale, key);
        if (!node) {
            return wide(absent);
        }
        const std::optional<Integer> value =
            parse_integer(document_->text(*node));
        if (!value) {
            return wide(absent);
        }
        return Wide{.negative = value->negative && value->magnitude != 0,
                    .magnitude = value->magnitude,
                    .overflow = false};
    }

    // Where CF-516 is placed: at the factor that makes the range, `gain` or
    // `offset`, the one the instance wrote first, so that an instance's own
    // override is shown at its line (item 1 of the delta review of #149).
    [[nodiscard]] NodeId factor_at(NodeId scale) const {
        const std::optional<NodeId> gain = child(scale, "gain");
        const std::optional<NodeId> offset = child(scale, "offset");
        for (const std::optional<NodeId>& factor : {gain, offset}) {
            if (factor && has_own_part(*factor)) {
                return *factor;
            }
        }
        return gain.value_or(offset.value_or(scale));
    }

    // CF-504 or CF-516 (4.7): every raw value, times `gain`, plus `offset`,
    // must fit the integer value type. Without a scaling, a raw type the
    // value type cannot hold is CF-504.
    void check_scaling_range(NodeId point, NodeId address,
                             const std::string& raw, const std::string& type) {
        const std::optional<std::pair<Wide, Wide>> range =
            range_of(address, raw);
        if (!range) {
            return;
        }
        const std::optional<NodeId> scale = child_map(point, "scale");
        const Wide gain = scale ? factor_of(*scale, "gain", 1) : wide(1);
        const Wide offset = scale ? factor_of(*scale, "offset", 0) : wide(0);
        for (const Wide& raw_value : {range->first, range->second}) {
            if (fits(plus(times(raw_value, gain), offset), type)) {
                continue;
            }
            if (scale) {
                error(
                    CF_SCALING_RANGE, factor_at(*scale),
                    quoted_tag() + ": raw x gain + offset can exceed " + type);
            } else {
                const std::optional<NodeId> written =
                    child(point, "value_type");
                std::string message = quoted_tag();
                message += ": value_type " + type;
                message += derived_from(point, raw);
                message += " cannot hold " + raw;
                error(CF_VALUE_TYPE, written.value_or(address),
                      std::move(message));
            }
            return;
        }
    }

    const SchemaSet* schemas_;
    const ExpandedTree* tree_;
    const Document* document_;
    Diagnostics* diagnostics_;
    std::string protocol_;
    std::string backend_;
    std::string tag_;
    std::string point_name_;
    std::set<std::string, std::less<>> global_enums_;
    std::set<std::string, std::less<>> device_enums_;
    // Per node of the document: 1 if its value was computed at expansion.
    std::vector<std::uint8_t> computed_;
    bool any_computed_ = false;
    std::map<std::string, KeyRules, std::less<>> key_rules_;
    std::map<std::string, std::vector<ValueError>, std::less<>> checked_;
    std::string device_name_;
    // The device's own key being checked, for the note (`read`, `health`).
    std::string device_key_;
    // A computed value of the point being checked was wrong (M5).
    bool computed_failed_ = false;
    GroupedErrors grouped_;
    Status status_;
    std::size_t points_checked_ = 0;
};

}  // namespace

Status check_merged_points(const ExpandedTree& tree,
                           std::span<const CheckedFile> files,
                           Diagnostics& diagnostics, const SchemaSet& schemas,
                           std::size_t* points_checked) {
    Checker checker(tree, files, diagnostics, schemas);
    const Status status = checker.run();
    if (points_checked != nullptr) {
        *points_checked = checker.points_checked();
    }
    return status;
}

}  // namespace scada::conf
