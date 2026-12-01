// The compile step (driver interface contract 2.1, 3.1, 17; D-185): the
// framework's pass over the common keys of the expanded file. Review by a
// person: the outputs and their fail-safe actions are what the driver acts
// on.

#include "scada/driver/compile.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/tag/types.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::driver {

namespace {

namespace defaults = conf::defaults;
using conf::Document;
using conf::NodeId;
using conf::NodeKind;

// A key's range as the contract states it (4.6, 4.7); validation refused a
// value outside it already, so a refusal here is a second line.
struct Range {
    std::int64_t lo;
    std::int64_t hi;
};

constexpr std::int64_t MILLISECOND = defaults::MILLISECOND;
constexpr std::int64_t SECOND = defaults::SECOND;
constexpr std::int64_t MINUTE = 60 * SECOND;
constexpr std::int64_t HOUR = 60 * MINUTE;
constexpr std::int64_t DAY = 24 * HOUR;

constexpr Range PERIOD{.lo = 10 * MILLISECOND, .hi = DAY};
constexpr Range PRIORITY{.lo = 1, .hi = 16};
constexpr Range PACING{.lo = 0, .hi = 60 * SECOND};
constexpr Range RECONNECT{.lo = 100 * MILLISECOND, .hi = 10 * MINUTE};
constexpr Range PENDING_WRITES{.lo = 1, .hi = 256};
constexpr Range LOST_AFTER{.lo = 1, .hi = 10};
constexpr Range TIMEOUT{.lo = 10 * MILLISECOND, .hi = 60 * SECOND};
constexpr Range PER_VALUE{.lo = 0, .hi = 10 * SECOND};
constexpr Range RETRIES{.lo = 0, .hi = 10};
constexpr Range DEMOTE{.lo = 1, .hi = 100};
constexpr Range BACKOFF{.lo = SECOND, .hi = HOUR};
constexpr Range GRACE{.lo = 0, .hi = 10 * MINUTE};
constexpr Range KEEPALIVE{.lo = SECOND, .hi = HOUR};
constexpr Range MAX_AGE{.lo = 10 * MILLISECOND, .hi = DAY};
constexpr std::int64_t MAX_VALUES_PER_REQUEST = 65'535;
constexpr Range CONNECT_TIMEOUT{.lo = 100 * MILLISECOND, .hi = 60 * SECOND};

// Reads the framework's keys of one expanded tree, refusing a value it
// cannot take with its place (`expanded_diagnostic`).
class Reader {
public:
    Reader(const conf::ExpandedTree& tree, conf::Diagnostics& errors)
        : tree_(&tree), document_(&tree.document), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const Document& document() const noexcept {
        return *document_;
    }

    void refuse(std::uint16_t code, NodeId node, std::string message) {
        ok_ = false;
        errors_->add(
            conf::expanded_diagnostic(*tree_, code, node, std::move(message)));
    }

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    // The items of the sequence at `key`; none if there is no sequence.
    [[nodiscard]] std::span<const NodeId> items(NodeId map,
                                                std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SEQUENCE) {
            return {};
        }
        return document_->items(*node);
    }

    // The text of the scalar at `key`, or nothing.
    [[nodiscard]] std::optional<std::string_view> text(
        NodeId map, std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SCALAR) {
            return std::nullopt;
        }
        return document_->text(*node);
    }

    // A required name.
    std::string name(NodeId map, std::string_view what) {
        const std::optional<std::string_view> found = text(map, "name");
        if (!found || found->empty()) {
            refuse(FRAMEWORK_REFUSAL_MISSING, map,
                   std::string(what) + " has no name");
            return {};
        }
        return std::string(*found);
    }

    std::int64_t duration(NodeId map, std::string_view key,
                          std::int64_t fallback, Range range) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        return duration_at(*node, key, range).value_or(fallback);
    }

    std::optional<std::int64_t> duration_at(NodeId node, std::string_view key,
                                            Range range) {
        const Result<std::int64_t> read =
            conf::to_duration_ns(*document_, node);
        if (!read.ok() || read.value() < range.lo || read.value() > range.hi) {
            refuse(FRAMEWORK_REFUSAL_VALUE, node,
                   "`" + std::string(key) + "` is not a duration in range");
            return std::nullopt;
        }
        return read.value();
    }

    std::int64_t integer(NodeId map, std::string_view key,
                         std::int64_t fallback, Range range) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        return integer_at(*node, key, range).value_or(fallback);
    }

    std::optional<std::int64_t> integer_at(NodeId node, std::string_view key,
                                           Range range) {
        const Result<std::int64_t> read = conf::to_int64(*document_, node);
        if (!read.ok() || read.value() < range.lo || read.value() > range.hi) {
            refuse(FRAMEWORK_REFUSAL_VALUE, node,
                   "`" + std::string(key) + "` is not an integer in range");
            return std::nullopt;
        }
        return read.value();
    }

    bool boolean(NodeId map, std::string_view key, bool fallback) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        const Result<bool> read = conf::to_bool(*document_, *node);
        if (!read.ok()) {
            refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                   "`" + std::string(key) + "` is not true or false");
            return fallback;
        }
        return read.value();
    }

private:
    const conf::ExpandedTree* tree_;
    const Document* document_;
    conf::Diagnostics* errors_;
    bool ok_ = true;
};

// --- Channels ------------------------------------------------------------

void compile_poll_groups(Reader& reader, NodeId channel, CompiledChannel& out) {
    const std::optional<NodeId> groups = reader.child(channel, "poll_groups");
    if (!groups) {
        for (const defaults::PollGroup& group : defaults::POLL_GROUPS) {
            out.poll_groups.push_back(CompiledPollGroup{
                .name = std::string(group.name),
                .period_ns = group.period_ns,
                .priority = static_cast<std::uint8_t>(group.priority)});
        }
        return;
    }
    for (const conf::Entry& entry : reader.document().entries(*groups)) {
        CompiledPollGroup group{
            .name = std::string(reader.document().text(entry.key))};
        // Both keys are required (4.6): never a default.
        const std::optional<NodeId> period =
            reader.child(entry.value, "period");
        const std::optional<NodeId> priority =
            reader.child(entry.value, "priority");
        if (!period || !priority) {
            reader.refuse(
                FRAMEWORK_REFUSAL_MISSING, entry.key,
                "poll group " + group.name + " needs a period and a priority");
            continue;
        }
        group.period_ns =
            reader.duration_at(*period, "period", PERIOD).value_or(PERIOD.lo);
        group.priority = static_cast<std::uint8_t>(
            reader.integer_at(*priority, "priority", PRIORITY)
                .value_or(PRIORITY.lo));
        out.poll_groups.push_back(std::move(group));
    }
}

void compile_channel_keys(Reader& reader, NodeId channel,
                          CompiledChannel& out) {
    out.name = reader.name(channel, "a channel");
    out.enabled = reader.boolean(channel, "enabled", defaults::ENABLED);
    compile_poll_groups(reader, channel, out);
    out.pacing.min_request_interval_ns =
        reader.duration(channel, "min_request_interval",
                        defaults::MIN_REQUEST_INTERVAL_NS, PACING);
    out.pacing.min_write_interval_ns = reader.duration(
        channel, "min_write_interval", defaults::MIN_WRITE_INTERVAL_NS, PACING);
    if (const std::optional<NodeId> reconnect =
            reader.child(channel, "reconnect")) {
        out.connection.reconnect_min_ns = reader.duration(
            *reconnect, "min", defaults::RECONNECT_MIN_NS, RECONNECT);
        out.connection.reconnect_max_ns = reader.duration(
            *reconnect, "max", defaults::RECONNECT_MAX_NS, RECONNECT);
        if (out.connection.reconnect_max_ns < out.connection.reconnect_min_ns) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, *reconnect,
                          "`reconnect.max` is below `reconnect.min`");
        }
    }
    out.connection.lost_after_timeouts = static_cast<std::uint32_t>(
        reader.integer(channel, "lost_after_timeouts",
                       defaults::LOST_AFTER_TIMEOUTS, LOST_AFTER));
    out.connection.connect_timeout_ns =
        reader.duration(channel, "connect_timeout",
                        defaults::CONNECT_TIMEOUT_NS, CONNECT_TIMEOUT);
    out.max_pending_writes = static_cast<std::size_t>(
        reader.integer(channel, "max_pending_writes",
                       defaults::MAX_PENDING_WRITES, PENDING_WRITES));
}

// --- Devices -------------------------------------------------------------

void compile_failure_keys(Reader& reader, NodeId device, FailureRules& out) {
    out.timeout_ns =
        reader.duration(device, "timeout", defaults::TIMEOUT_NS, TIMEOUT);
    // `write_timeout` defaults to the device's `timeout` (4.6).
    out.write_timeout_ns =
        reader.duration(device, "write_timeout", out.timeout_ns, TIMEOUT);
    out.write_timeout_per_value_ns =
        reader.duration(device, "write_timeout_per_value",
                        defaults::WRITE_TIMEOUT_PER_VALUE_NS, PER_VALUE);
    out.retries = static_cast<std::uint8_t>(
        reader.integer(device, "retries", defaults::RETRIES, RETRIES));
    out.busy_retries = static_cast<std::uint8_t>(reader.integer(
        device, "busy_retries", defaults::BUSY_RETRIES, RETRIES));
    out.demote_after = static_cast<std::uint8_t>(
        reader.integer(device, "demote_after", defaults::DEMOTE_AFTER, DEMOTE));
    out.backoff_ns =
        reader.duration(device, "backoff", defaults::BACKOFF_NS, BACKOFF);
    out.backoff_max_ns = reader.duration(device, "backoff_max",
                                         defaults::BACKOFF_MAX_NS, BACKOFF);
    out.startup_grace_ns = reader.duration(device, "startup_grace",
                                           defaults::STARTUP_GRACE_NS, GRACE);
}

void compile_device_keys(Reader& reader, NodeId device, CompiledDevice& out) {
    out.name = reader.name(device, "a device");
    out.enabled = reader.boolean(device, "enabled", defaults::ENABLED);
    compile_failure_keys(reader, device, out.failure);
    out.pacing.min_request_interval_ns =
        reader.duration(device, "min_request_interval",
                        defaults::MIN_REQUEST_INTERVAL_NS, PACING);
    out.pacing.min_write_interval_ns = reader.duration(
        device, "min_write_interval", defaults::MIN_WRITE_INTERVAL_NS, PACING);
    // `keepalive`: a duration or `off`, the default (4.6).
    if (const std::optional<NodeId> keepalive =
            reader.child(device, "keepalive")) {
        if (reader.text(device, "keepalive") != "off") {
            out.keepalive_ns =
                reader.duration_at(*keepalive, "keepalive", KEEPALIVE)
                    .value_or(0);
        }
    }
    // `on_mismatch`: `refuse` unless the file says `warn` (4.8).
    out.refuse_on_mismatch = reader.text(device, "on_mismatch") != "warn";
    // `max_values_per_request`: the protocol's limit when not given (4.6);
    // 0 in ReadRules is no limit of the framework's own.
    out.read_rules.max_values = static_cast<std::uint32_t>(
        reader.integer(device, "max_values_per_request", 0,
                       Range{.lo = 1, .hi = MAX_VALUES_PER_REQUEST}));
}

// --- Points --------------------------------------------------------------

std::optional<std::uint32_t> group_index(const CompiledChannel& channel,
                                         std::string_view name) {
    for (std::size_t index = 0; index < channel.poll_groups.size(); ++index) {
        if (channel.poll_groups[index].name == name) {
            return static_cast<std::uint32_t>(index);
        }
    }
    return std::nullopt;
}

// `access` (4.7): `ro` when not given; another word is refused.
Access access_of(Reader& reader, NodeId point) {
    const std::optional<NodeId> node = reader.child(point, "access");
    if (!node) {
        return Access::RO;
    }
    const std::string_view text = reader.document().text(*node);
    if (text == "rw") {
        return Access::RW;
    }
    if (text == "wo") {
        return Access::WO;
    }
    if (text != "ro") {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                      "`access` is ro, rw or wo");
    }
    return Access::RO;
}

// `storage` (4.7): required for a writable point (CF-619), never a
// default, because a wrong `volatile` would let writes wear out flash.
bool storage_nvm(Reader& reader, NodeId point, Access access,
                 const std::string& name) {
    const std::optional<NodeId> node = reader.child(point, "storage");
    if (!node) {
        if (access != Access::RO) {
            reader.refuse(FRAMEWORK_REFUSAL_MISSING, point,
                          "writable point " + name + " needs a storage");
        }
        return false;
    }
    const std::string_view text = reader.document().text(*node);
    if (text != "volatile" && text != "nvm") {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                      "`storage` is volatile or nvm");
        return false;
    }
    return text == "nvm";
}

void compile_write_limits(Reader& reader, NodeId point, bool nvm,
                          WriteLimits& out) {
    const std::optional<NodeId> limits = reader.child(point, "write_limits");
    if (!limits) {
        if (nvm) {
            out.min_interval_ns = defaults::NVM_WRITE_MIN_INTERVAL_NS;
            out.max_per_day =
                static_cast<std::uint64_t>(defaults::NVM_WRITE_MAX_PER_DAY);
        }
        return;
    }
    // A member an `nvm` point leaves out is the nvm default, never "no
    // limit" (the lead's ruling, D-185); 0 for a volatile one.
    out.min_interval_ns = reader.duration(
        *limits, "min_interval", nvm ? defaults::NVM_WRITE_MIN_INTERVAL_NS : 0,
        Range{.lo = MILLISECOND,
              .hi = std::numeric_limits<std::int64_t>::max()});
    out.max_per_day = static_cast<std::uint64_t>(reader.integer(
        *limits, "max_per_day", nvm ? defaults::NVM_WRITE_MAX_PER_DAY : 0,
        Range{.lo = 0, .hi = MAX_WRITES_PER_DAY}));
}

void compile_point_keys(Reader& reader, NodeId point,
                        const CompiledChannel& channel, CompiledPoint& out) {
    out.name = reader.name(point, "a point");
    out.access = access_of(reader, point);
    out.nvm = storage_nvm(reader, point, out.access, out.name);
    out.dangerous = reader.boolean(point, "dangerous", false);
    out.rules.invert = reader.boolean(point, "invert", false);
    out.rules.has_tag = reader.boolean(point, "tag", true);
    compile_write_limits(reader, point, out.nvm, out.write_limits);
    if (out.access == Access::WO) {
        return;  // never read: no poll group, no max_age (4.7, CF-614)
    }
    const std::string_view group =
        reader.text(point, "poll_group").value_or(defaults::POLL_GROUP);
    out.poll_group = group_index(channel, group);
    if (!out.poll_group) {
        reader.refuse(FRAMEWORK_REFUSAL_TARGET,
                      reader.child(point, "poll_group").value_or(point),
                      "the poll group of point " + out.name +
                          " is not one of its channel");
        return;
    }
    const std::int64_t period = channel.poll_groups[*out.poll_group].period_ns;
    out.rules.max_age_ns = reader.duration(
        point, "max_age", defaults::MAX_AGE_PERIODS * period, MAX_AGE);
}

// `bits` (5.4): a bit number to a name or to `{ name, invert, ... }`; the
// tag of each is `<device>.<name>`.
void compile_bits(Reader& reader, NodeId point, PointRules& out) {
    const std::optional<NodeId> bits = reader.child(point, "bits");
    if (!bits) {
        return;
    }
    const Document& document = reader.document();
    for (const conf::Entry& entry : document.entries(*bits)) {
        const std::optional<std::int64_t> number = reader.integer_at(
            entry.key, "bits", Range{.lo = 0, .hi = MAX_BIT_NUMBER});
        BitRule bit{.bit = static_cast<std::uint8_t>(number.value_or(0))};
        if (document.kind(entry.value) == NodeKind::SCALAR) {
            bit.name = std::string(document.text(entry.value));
        } else {
            bit.name = reader.name(entry.value, "a bit");
            bit.invert = reader.boolean(entry.value, "invert", false);
        }
        out.bits.push_back(std::move(bit));
    }
}

// The framework's pass: every channel, device and point in the order of
// the file, so that the protocol's `configure` meets the same objects.
void compile_common(Reader& reader, NodeId root, CompiledConfig& out) {
    const Document& document = reader.document();
    const std::optional<NodeId> channels = reader.child(root, "channels");
    if (!channels) {
        return;  // a driver with no channel (13.7)
    }
    for (const NodeId item : document.items(*channels)) {
        CompiledChannel& channel = out.channels.emplace_back();
        const std::optional<NodeId> keys = reader.child(item, "channel");
        if (!keys) {
            reader.refuse(FRAMEWORK_REFUSAL_MISSING, item,
                          "a channel file has no `channel`");
            continue;
        }
        compile_channel_keys(reader, *keys, channel);
        const std::optional<NodeId> devices = reader.child(item, "devices");
        if (!devices) {
            continue;
        }
        for (const NodeId device_node : document.items(*devices)) {
            CompiledDevice& device = channel.devices.emplace_back();
            compile_device_keys(reader, device_node, device);
            const std::optional<NodeId> points =
                reader.child(device_node, "points");
            if (!points) {
                continue;
            }
            for (const NodeId point_node : document.items(*points)) {
                CompiledPoint& point = device.points.emplace_back();
                compile_point_keys(reader, point_node, channel, point);
                compile_bits(reader, point_node, point.rules);
            }
        }
    }
}

// The tag type of each point (CS 4.7): `value_type` when given; otherwise
// derived from the raw kind the protocol's `configure` set. The derivation
// from `scale`, `exponent_from`, `kind` and `enum` comes with the rules
// pass (D-185); until then a point with one of them gives its `value_type`.
std::optional<tag::TagType> value_type_of(std::string_view text) {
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

tag::TagType derived_type(const PointRules& rules) {
    switch (rules.raw_kind) {
        case RawKind::BOOL:
            return tag::TagType::BOOL;
        case RawKind::FLOAT:
            return tag::TagType::FLOAT64;
        case RawKind::STRING:
            return tag::TagType::STRING;
        case RawKind::UNSIGNED:
            return rules.raw_width == RAW_MAX_WIDTH ? tag::TagType::UINT64
                                                    : tag::TagType::INT64;
        case RawKind::SIGNED:
        case RawKind::TIME:
            break;
    }
    return tag::TagType::INT64;
}

// The tag type of one point, after the protocol's `configure`: its
// `value_type`, else derived from the raw kind.
void compile_tag_type(Reader& reader, NodeId point_node, PointRules& rules) {
    rules.tag_type = derived_type(rules);
    const std::optional<NodeId> given = reader.child(point_node, "value_type");
    if (!given) {
        return;
    }
    const std::optional<tag::TagType> type = value_type_of(
        reader.text(point_node, "value_type").value_or(std::string_view()));
    if (!type) {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, *given,
                      "`value_type` is not a type of 4.7");
        return;
    }
    rules.tag_type = *type;
}

// Bits (5.4) need an integer word, and their names, with the device's
// points, are unique (CF-416): a second line behind validation.
void check_bits(Reader& reader, NodeId point_node, const PointRules& rules,
                std::set<std::string, std::less<>>& names) {
    const std::optional<NodeId> bits = reader.child(point_node, "bits");
    if (!bits) {
        return;
    }
    if (rules.raw_kind == RawKind::FLOAT || rules.raw_kind == RawKind::STRING) {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, *bits,
                      "bits need an integer raw type");
    }
    const std::span<const conf::Entry> entries =
        reader.document().entries(*bits);
    for (std::size_t index = 0;
         index < entries.size() && index < rules.bits.size(); ++index) {
        if (!names.insert(rules.bits[index].name).second) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, entries[index].value,
                          "the name " + rules.bits[index].name +
                              " is taken by another point or bit");
        }
    }
}

// The device's points after the protocol's `configure`, then its plan
// (6.3), with one empty list per poll group of its channel. A refusal of
// the plan stands at the device.
void compile_device_after(Reader& reader, const FrameProtocol& protocol,
                          NodeId device_node, std::size_t groups,
                          CompiledDevice& device) {
    std::set<std::string, std::less<>> names;
    for (const CompiledPoint& point : device.points) {
        names.insert(point.name);
    }
    std::size_t point_index = 0;
    for (const NodeId point_node : reader.items(device_node, "points")) {
        if (point_index >= device.points.size()) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, point_node,
                          "the protocol changed the device's points");
            return;
        }
        PointRules& rules = device.points[point_index++].rules;
        compile_tag_type(reader, point_node, rules);
        check_bits(reader, point_node, rules, names);
    }
    if (!reader.ok()) {
        return;
    }
    device.plan.by_group.assign(groups, {});
    const Status planned =
        protocol.plan(device, device.read_rules, device.plan);
    if (!planned.ok()) {
        reader.refuse(FRAMEWORK_REFUSAL_VALUE, device_node,
                      "device " + device.name + " cannot be planned: " +
                          std::string(planned.message()));
    }
}

// After the protocol's `configure`, in the order of the file; every index
// into `out` is checked, as the protocol may have changed its sizes.
void compile_after_configure(Reader& reader, const FrameProtocol& protocol,
                             NodeId root, CompiledConfig& out) {
    std::size_t channel_index = 0;
    for (const NodeId item : reader.items(root, "channels")) {
        if (channel_index >= out.channels.size()) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, item,
                          "the protocol changed the channels");
            return;
        }
        CompiledChannel& channel = out.channels[channel_index++];
        std::size_t device_index = 0;
        for (const NodeId device_node : reader.items(item, "devices")) {
            if (device_index >= channel.devices.size()) {
                reader.refuse(FRAMEWORK_REFUSAL_VALUE, device_node,
                              "the protocol changed the devices");
                return;
            }
            compile_device_after(reader, protocol, device_node,
                                 channel.poll_groups.size(),
                                 channel.devices[device_index++]);
        }
    }
}

Status compile_all(const CompileSource& source, const FrameProtocol& protocol,
                   CompiledConfig& out, conf::Diagnostics& errors) {
    if (source.file == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "no expanded file"};
    }
    const conf::ExpandedTree& tree = source.file->tree;
    Reader reader(tree, errors);
    const NodeId root = tree.document.root();
    CompiledConfig built;
    compile_common(reader, root, built);
    built.sources = source.sources;
    // The point rules and the outputs are not compiled yet (8a-2b, 8a-2c).
    built.partial = true;
    if (!reader.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
    }
    const std::size_t before = errors.error_count();
    const Status configured = protocol.configure(
        DriverConfig{.document = &tree.document, .root = root, .tree = &tree},
        built, errors);
    // A protocol refusal stops the compile, also when `configure` says OK.
    if (!configured.ok() || errors.error_count() != before) {
        return configured.ok() ? Status{StatusCode::INVALID_ARGUMENT,
                                        "the protocol refused the file"}
                               : configured;
    }
    compile_after_configure(reader, protocol, root, built);
    if (!reader.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
    }
    out = std::move(built);
    return {};
}

}  // namespace

Status compile_config(const CompileSource& source,
                      const FrameProtocol& protocol, CompiledConfig& out,
                      conf::Diagnostics& errors) noexcept {
    try {
        return compile_all(source, protocol, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

}  // namespace scada::driver
