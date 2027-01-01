// The compile step (driver interface contract 2.1, 3.1, 17; D-185): the
// framework's pass over the common keys of the expanded file. Review by a
// person: the outputs and their fail-safe actions are what the driver acts
// on.

#include "scada/driver/compile.h"

#include "binding.h"
#include "compile_outputs.h"
#include "compile_reader.h"
#include "compile_rules.h"
#include "pacing_warnings.h"
#include "reload_digest.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "stop_budget_refusal.h"
#include "write_list_warnings.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver {

namespace {

namespace defaults = conf::defaults;
using conf::Document;
using conf::NodeId;
using conf::NodeKind;
using detail::Binding;
using detail::HalBinding;
using detail::ProtocolBinding;
using detail::Range;
using detail::Reader;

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
    // `idle_timeout`: informative (CS 4.6), so never refused here; stage 3
    // checks its form. Read for CW-642 only (D-385).
    if (const std::optional<NodeId> idle =
            reader.child(device, "idle_timeout")) {
        const Result<std::int64_t> read =
            conf::to_duration_ns(reader.document(), *idle);
        out.idle_timeout_ns = read.ok() && read.value() > 0 ? read.value() : 0;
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

// After the file's points, one point per `identify` check that reads an
// `address` (CS 4.8; D-147): no tag, no poll group; the protocol binds it.
void add_identity_points(Reader& reader, NodeId device_node,
                         CompiledDevice& device) {
    std::size_t check = 0;
    for (const NodeId item : reader.items(device_node, "identify")) {
        if (reader.child(item, "address")) {
            CompiledPoint& point = device.points.emplace_back();
            point.name = "#identify." + std::to_string(check);
            point.rules.has_tag = false;
        }
        ++check;
    }
}

// The framework's pass: every channel, device and point in the order of
// the file, so that the protocol's `configure` meets the same objects.
void compile_common(Reader& reader, detail::Digester& digester, NodeId root,
                    CompiledConfig& out) {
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
        channel.digests = digester.channel(item);
        const std::optional<NodeId> devices = reader.child(item, "devices");
        if (!devices) {
            continue;
        }
        for (const NodeId device_node : document.items(*devices)) {
            CompiledDevice& device = channel.devices.emplace_back();
            compile_device_keys(reader, device_node, device);
            device.digests = digester.device(device_node);
            device.enums_digest = digester.enums(device_node);
            // Reserved whole (D-240): the points and the identify checks
            // that read an address, at most one point each.
            const std::span<const NodeId> point_nodes =
                reader.items(device_node, "points");
            device.points.reserve(point_nodes.size() +
                                  reader.items(device_node, "identify").size());
            for (const NodeId point_node : point_nodes) {
                CompiledPoint& point = device.points.emplace_back();
                compile_point_keys(reader, point_node, channel, point);
                compile_bits(reader, point_node, point.rules);
            }
            add_identity_points(reader, device_node, device);
        }
    }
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

// The device's points after the protocol's `configure`, then its rules.
void compile_device_after(Reader& reader, NodeId device_node,
                          detail::RulesContext& context,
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
        check_bits(reader, point_node, device.points[point_index++].rules,
                   names);
    }
    // The rules pass (compile_rules.cpp): the tag type and every point
    // rule, in the order of the file.
    detail::compile_device_rules(reader, device_node, device, context);
}

// A device to plan once the file may be freed: where a refusal of its
// plan stands (at the device), and its channel's number of poll groups.
struct ToPlan {
    CompiledDevice* device;
    std::size_t groups;
    conf::Diagnostic place;
};

// After the protocol's `configure`, in the order of the file; every index
// into `out` is checked, as the protocol may have changed its sizes. The
// devices are planned later, without the file.
std::vector<ToPlan> compile_after_configure(Reader& reader, NodeId root,
                                            const CompileSource& settings,
                                            CompiledConfig& out) {
    detail::RulesContext context{
        .source = settings.zones,
        .owned = &out.zones,
        .max_pattern_work = settings.health_pattern_work};
    std::vector<ToPlan> plans;
    std::size_t channel_index = 0;
    for (const NodeId item : reader.items(root, "channels")) {
        if (channel_index >= out.channels.size()) {
            reader.refuse(FRAMEWORK_REFUSAL_VALUE, item,
                          "the protocol changed the channels");
            return plans;
        }
        CompiledChannel& channel = out.channels[channel_index++];
        std::size_t device_index = 0;
        for (const NodeId device_node : reader.items(item, "devices")) {
            if (device_index >= channel.devices.size()) {
                reader.refuse(FRAMEWORK_REFUSAL_VALUE, device_node,
                              "the protocol changed the devices");
                return plans;
            }
            CompiledDevice& device = channel.devices[device_index++];
            compile_device_after(reader, device_node, context, device);
            plans.push_back(
                ToPlan{.device = &device,
                       .groups = channel.poll_groups.size(),
                       .place = reader.diagnostic(FRAMEWORK_REFUSAL_VALUE,
                                                  device_node, std::string())});
        }
    }
    return plans;
}

// Plans each device (6.3), with one empty list per poll group of its
// channel; a refusal stands at the device. The plan keeps only what it
// uses: its requests, one per part of each split form, are most of a
// device's compiled memory. A protocol out of memory (RESOURCE_EXHAUSTED,
// DI 2.2) ends the compile with that status: the file is not refused, the
// load is retried (D-250).
// The code of a refused plan (17.1; D-384): the protocol's own, 650 to
// 699, for points it cannot read within the request limits (OUT_OF_RANGE);
// otherwise, or for a code outside its range, the framework's CF-641.
std::uint16_t plan_refusal_code(const Binding& binding, const Status& planned) {
    constexpr std::uint16_t FIRST_PROTOCOL_CODE = 650;
    constexpr std::uint16_t LAST_PROTOCOL_CODE = 699;
    const FrameProtocol* protocol = binding.frame_protocol();
    if (planned.code() != StatusCode::OUT_OF_RANGE || protocol == nullptr) {
        return FRAMEWORK_REFUSAL_VALUE;
    }
    const std::uint16_t code = protocol->plan_refusal_code();
    return code >= FIRST_PROTOCOL_CODE && code <= LAST_PROTOCOL_CODE
               ? code
               : FRAMEWORK_REFUSAL_VALUE;
}

Status plan_devices(const Binding& binding, std::vector<ToPlan>& plans,
                    conf::Diagnostics& errors) {
    bool planned_all = true;
    for (ToPlan& each : plans) {
        CompiledDevice& device = *each.device;
        device.plan.by_group.assign(each.groups, {});
        const Status planned =
            binding.plan(device, device.read_rules, device.plan);
        if (planned.code() == StatusCode::RESOURCE_EXHAUSTED) {
            return planned;
        }
        if (!planned.ok()) {
            each.place.code = plan_refusal_code(binding, planned);
            each.place.message =
                "device " + device.name +
                " cannot be planned: " + std::string(planned.message());
            errors.add(std::move(each.place));
            planned_all = false;
            continue;
        }
        device.plan.requests.shrink_to_fit();
        // D-366: once demoted, nothing but a connect or a restart would
        // poll it again. A HAL plans no requests (13.5).
        // D-383 (6.5, E1 of D-135): no request can keep it alive.
        if (binding.frame_protocol() != nullptr && device.enabled &&
            device.keepalive_ns > 0 && !device.plan.keepalive.has_value()) {
            conf::Diagnostic warning = each.place;
            warning.severity = conf::Severity::WARNING;
            warning.code = FRAMEWORK_WARNING_NO_KEEPALIVE;
            warning.message =
                "device " + device.name +
                ": keepalive cannot be served: every request reads a "
                "side_effect or exclusive range or is part of a chain that "
                "cannot be read alone; no keep-alive is sent";
            errors.add(std::move(warning));
        }
        if (binding.frame_protocol() != nullptr && device.enabled &&
            !probeable(device.plan)) {
            conf::Diagnostic warning = std::move(each.place);
            warning.severity = conf::Severity::WARNING;
            warning.code = FRAMEWORK_WARNING_NO_PROBE;
            warning.message =
                "device " + device.name +
                ": no request can probe it without reading a side_effect or "
                "exclusive range; once demoted it is polled again only after "
                "a reconnect or a restart (a reload that changes it, or of "
                "the process)";
            errors.add(std::move(warning));
        }
    }
    if (!planned_all) {
        return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
    }
    return {};
}

// A local output's start level is the backend's to compile (13.5): one
// that `describe_channels` left without `at_start` would leave the line at
// no defined level, so the framework refuses it at its place (CF-642).
void refuse_outputs_without_at_start(
    Reader& reader, std::span<const detail::OutputPlace> places,
    const CompiledConfig& built) {
    for (const detail::OutputPlace& place : places) {
        const CompiledOutput& output = built.channels.at(place.channel)
                                           .devices.at(place.device)
                                           .outputs.at(place.output);
        if (output.fail_safe.at_start == AtStart::NOT_COMPILED) {
            reader.refuse(FRAMEWORK_REFUSAL_MISSING, place.node,
                          "output " + output.name +
                              " is local and its backend compiled no "
                              "at_start (hold or safe)");
        }
    }
}

// The row digests of each output placed (D-214): its target point is the
// file's point at the target's index, when it is one of the file's points
// (an identity point is not).
void digest_outputs(const Reader& reader, detail::Digester& digester,
                    NodeId root, std::span<const detail::OutputPlace> places,
                    const conf::ExpandedConfig& file, CompiledConfig& out) {
    const std::span<const NodeId> channels = reader.items(root, "channels");
    for (const detail::OutputPlace& place : places) {
        if (place.channel >= channels.size() ||
            place.channel >= out.channels.size()) {
            continue;
        }
        const std::span<const NodeId> devices =
            reader.items(channels[place.channel], "devices");
        CompiledChannel& channel = out.channels[place.channel];
        if (place.device >= devices.size() ||
            place.device >= channel.devices.size() ||
            place.output >= channel.devices[place.device].outputs.size()) {
            continue;
        }
        const NodeId device = devices[place.device];
        CompiledOutput& output =
            channel.devices[place.device].outputs[place.output];
        const std::span<const NodeId> points = reader.items(device, "points");
        const std::optional<NodeId> point =
            output.point < points.size()
                ? std::optional<NodeId>(points[output.point])
                : std::nullopt;
        output.digest = digester.output(
            place.node, point, channel.devices[place.device].enums_digest,
            out.live_digest,
            place.item < file.fail_safe.size() ? &file.fail_safe[place.item]
                                               : nullptr);
        output.authority_digest =
            digester.authority(place.node, place.item < file.authority.size()
                                               ? &file.authority[place.item]
                                               : nullptr);
    }
}

// The owner's ruling of 2026-12-13 (#105; D-286, amended): an enabled
// channel of a frame protocol whose stop budget (`stop_budget_ns`, what
// the driver waits for at a stop) exceeds STOP_BUDGET_LIMIT_NS is refused
// at the channel, naming the units' lists of several writes and the
// longest single write, so that an orderly stop ends within the installed
// unit's stop time. A HAL's channels have no write list a stop completes.
void refuse_stop_budgets(Reader& reader, NodeId root, const Binding& binding,
                         const CompiledConfig& built) {
    const FrameProtocol* protocol = binding.frame_protocol();
    if (protocol == nullptr) {
        return;
    }
    std::size_t index = 0;
    for (const NodeId item : reader.items(root, "channels")) {
        if (index >= built.channels.size()) {
            return;
        }
        const CompiledChannel& channel = built.channels[index++];
        if (!channel.enabled) {
            continue;
        }
        const std::int64_t budget = stop_budget_ns(channel, *protocol);
        if (budget <= STOP_BUDGET_LIMIT_NS) {
            continue;
        }
        reader.refuse(
            FRAMEWORK_REFUSAL_STOP_BUDGET, item,
            detail::stop_budget_refusal(channel, budget,
                                        stop_budget_parts(channel, *protocol)));
    }
}

// The place of each poll group of each channel, in the order of the
// compiled ones: its entry in the channel's `poll_groups`, or the channel
// itself for the default groups (CS 4.6). Taken before the file is freed,
// for the warnings given once the devices are planned (D-341). The groups
// are read where `compile_poll_groups` reads them, under the item's
// `channel` (#546: read on the item itself, they were never found).
std::vector<std::vector<conf::Diagnostic>> poll_group_places(
    const Reader& reader, NodeId root, const CompiledConfig& built) {
    std::vector<std::vector<conf::Diagnostic>> places;
    for (const NodeId item : reader.items(root, "channels")) {
        if (places.size() >= built.channels.size()) {
            break;
        }
        const CompiledChannel& channel = built.channels[places.size()];
        std::vector<conf::Diagnostic>& groups = places.emplace_back();
        const std::optional<NodeId> keys = reader.child(item, "channel");
        if (const std::optional<NodeId> listed =
                keys ? reader.child(*keys, "poll_groups") : std::nullopt) {
            for (const conf::Entry& entry :
                 reader.document().entries(*listed)) {
                groups.push_back(
                    reader.diagnostic(detail::WARNING_PACING, entry.key, {}));
            }
        } else {
            groups.assign(channel.poll_groups.size(),
                          reader.diagnostic(detail::WARNING_PACING, item, {}));
        }
    }
    return places;
}

// The place of each output of each device of each channel, in the order of
// the compiled ones: its item in the file's `outputs`. Taken before the file
// is freed, for CW-642, given once the devices are planned (D-385).
using OutputPlaces =
    std::vector<std::vector<std::vector<std::optional<conf::Diagnostic>>>>;

OutputPlaces output_places(const Reader& reader,
                           const std::vector<detail::OutputPlace>& outputs,
                           const CompiledConfig& built) {
    OutputPlaces places(built.channels.size());
    for (std::size_t channel = 0; channel < built.channels.size(); ++channel) {
        const std::vector<CompiledDevice>& devices =
            built.channels[channel].devices;
        places[channel].resize(devices.size());
        for (std::size_t device = 0; device < devices.size(); ++device) {
            places[channel][device].resize(devices[device].outputs.size());
        }
    }
    for (const detail::OutputPlace& output : outputs) {
        if (output.channel < places.size() &&
            output.device < places[output.channel].size() &&
            output.output < places[output.channel][output.device].size()) {
            places[output.channel][output.device][output.output] =
                reader.diagnostic(FRAMEWORK_WARNING_WRITE_LIST, output.node,
                                  {});
        }
    }
    return places;
}

// The warnings that need the plans: CW-606 and CW-608 (D-122, D-341) and
// CW-642 (D-385). A HAL's channels have no planned requests (13.5) and its
// outputs are local, sent by no list.
void warn_after_planning(
    const Binding& binding, const CompiledConfig& built,
    const std::vector<std::vector<conf::Diagnostic>>& group_places,
    const OutputPlaces& list_places, conf::Diagnostics& errors) {
    const FrameProtocol* protocol = binding.frame_protocol();
    if (protocol == nullptr) {
        return;
    }
    for (std::size_t index = 0;
         index < std::min(built.channels.size(), group_places.size());
         ++index) {
        detail::warn_unservable_groups(built.channels[index], *protocol,
                                       group_places[index], errors);
    }
    for (std::size_t index = 0;
         index < std::min(built.channels.size(), list_places.size()); ++index) {
        detail::warn_long_write_lists(built.channels[index], list_places[index],
                                      errors);
    }
}

// The compile of `file` with the sources and zones of `settings` (whose
// own `file` is not read). `owner`, when given, holds `file` and is freed
// once nothing more is read from it, before the devices are planned, so
// that the Document and the compiled points are not held at once.
Status compile_all(const conf::ExpandedConfig& file,
                   const CompileSource& settings,
                   std::unique_ptr<conf::ExpandedConfig>* owner,
                   const Binding& binding, CompiledConfig& out,
                   conf::Diagnostics& errors) {
    const conf::ExpandedTree& tree = file.tree;
    Reader reader(tree, errors);
    const NodeId root = tree.document.root();
    CompiledConfig built;
    // One Digester for the compile: its buffers are kept and reused.
    detail::Digester digester(tree.document);
    compile_common(reader, digester, root, built);
    built.live_digest = digester.enums(root);
    built.control_attach_grace_ns =
        file.process_settings.control_attach_grace_ns;
    if (file.process_settings.io_priority_value.has_value()) {
        // Checked by the loader: 2 to 98 (CS 3).
        built.io_priority =
            static_cast<int>(*file.process_settings.io_priority_value);
    }
    // Checked by the loader: 10 ms to 100 ms (CS 13.3).
    built.scan_period_ns = file.process_settings.scan_period_ns;
    // Each output on its target before `configure`, which compiles its
    // lists of writes (D-180); a refused output never reaches it.
    const std::vector<detail::OutputPlace> outputs =
        detail::place_outputs(reader, root, built);
    built.sources = settings.sources;
    if (!reader.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
    }
    const std::size_t before = errors.error_count();
    const Status configured = binding.configure(
        DriverConfig{.document = &tree.document, .root = root, .tree = &tree},
        built, errors);
    // A protocol refusal stops the compile, also when `configure` says OK.
    if (!configured.ok() || errors.error_count() != before) {
        return configured.ok() ? Status{StatusCode::INVALID_ARGUMENT,
                                        "the protocol refused the file"}
                               : configured;
    }
    // A channel the protocol cannot run is compiled as a disabled one
    // (D-244). A channel the file disables keeps no reason: it is not
    // run because of the file, and DI 11.3's record is for a channel
    // the file enables.
    for (CompiledChannel& channel : built.channels) {
        if (!channel.enabled) {
            channel.not_run.clear();
        } else if (!channel.not_run.empty()) {
            channel.enabled = false;
        }
    }
    // Whatever a protocol's `configure` set: only the compile with a HAL
    // makes an output local.
    for (CompiledChannel& channel : built.channels) {
        for (CompiledDevice& device : channel.devices) {
            for (CompiledOutput& output : device.outputs) {
                output.local = binding.outputs_need_at_start();
            }
        }
    }
    if (binding.outputs_need_at_start()) {
        refuse_outputs_without_at_start(reader, outputs, built);
        if (!reader.ok()) {
            return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
        }
    }
    std::vector<ToPlan> plans =
        compile_after_configure(reader, root, settings, built);
    detail::compile_outputs(reader, outputs, file.authority, file.fail_safe,
                            binding, built);
    digest_outputs(reader, digester, root, outputs, file, built);
    refuse_stop_budgets(reader, root, binding, built);
    if (!reader.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "the file is refused"};
    }
    const std::vector<std::vector<conf::Diagnostic>> group_places =
        poll_group_places(reader, root, built);
    const OutputPlaces list_places = output_places(reader, outputs, built);
    // Nothing below reads the file: `tree`, `root` and `reader` are not
    // used again.
    if (owner != nullptr) {
        owner->reset();
    }
    if (const Status planned = plan_devices(binding, plans, errors);
        !planned.ok()) {
        return planned;
    }
    warn_after_planning(binding, built, group_places, list_places, errors);
    out = std::move(built);
    return {};
}

// compile_config with the source's own file.
Status compile_source(const CompileSource& source, const Binding& binding,
                      CompiledConfig& out, conf::Diagnostics& errors) noexcept {
    if (source.file == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "no expanded file"};
    }
    try {
        return compile_all(*source.file, source, nullptr, binding, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

// compile_config with an owned file, freed before the devices are planned.
Status compile_owned(std::unique_ptr<conf::ExpandedConfig> file,
                     const CompileSource& settings, const Binding& binding,
                     CompiledConfig& out, conf::Diagnostics& errors) noexcept {
    if (file == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "no expanded file"};
    }
    if (settings.file != nullptr) {
        return {StatusCode::INVALID_ARGUMENT,
                "the file is given both owned and in the settings"};
    }
    try {
        const conf::ExpandedConfig& held = *file;
        return compile_all(held, settings, &file, binding, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

}  // namespace

Status compile_config(const CompileSource& source,
                      const FrameProtocol& protocol, CompiledConfig& out,
                      conf::Diagnostics& errors) noexcept {
    const ProtocolBinding binding(protocol);
    return compile_source(source, binding, out, errors);
}

Status compile_config(std::unique_ptr<conf::ExpandedConfig> file,
                      const CompileSource& settings,
                      const FrameProtocol& protocol, CompiledConfig& out,
                      conf::Diagnostics& errors) noexcept {
    const ProtocolBinding binding(protocol);
    return compile_owned(std::move(file), settings, binding, out, errors);
}

Status compile_config(const CompileSource& source, const Hal& hal,
                      CompiledConfig& out, conf::Diagnostics& errors) noexcept {
    const HalBinding binding(hal);
    return compile_source(source, binding, out, errors);
}

Status compile_config(std::unique_ptr<conf::ExpandedConfig> file,
                      const CompileSource& settings, const Hal& hal,
                      CompiledConfig& out, conf::Diagnostics& errors) noexcept {
    const HalBinding binding(hal);
    return compile_owned(std::move(file), settings, binding, out, errors);
}

namespace detail {

namespace {

// Milliseconds of `nanos`, rounded up.
std::string ms_of(std::int64_t nanos) {
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    return std::to_string((nanos / NS_PER_MS) +
                          (nanos % NS_PER_MS != 0 ? 1 : 0));
}

}  // namespace

std::string stop_budget_refusal(const CompiledChannel& channel,
                                std::int64_t budget_ns,
                                std::span<const UnitBudget> parts) {
    std::string several;
    std::string single;
    for (const UnitBudget& part : parts) {
        if (part.device >= channel.devices.size()) {
            continue;
        }
        const std::string named = channel.devices[part.device].name + " " +
                                  ms_of(part.longest_ns) + " ms";
        if (part.single) {
            single = named;
        } else {
            several += several.empty() ? "" : ", ";
            several += named;
        }
    }
    std::string named_parts;
    if (!several.empty()) {
        named_parts = "lists of several writes: " + several;
    }
    if (!single.empty()) {
        named_parts += named_parts.empty() ? "" : "; ";
        named_parts += "longest single write: " + single;
    }
    std::string message = "channel " + channel.name + ": stop budget " +
                          ms_of(budget_ns) + " ms exceeds " +
                          ms_of(STOP_BUDGET_LIMIT_NS) + " ms (" + named_parts +
                          ")";
    if (channel.transport == TransportKind::RTU_OVER_TCP) {
        // Why a step counts its time-out twice here (7.1; D-372), so that
        // the user knows which keys to lower.
        message +=
            "; on rtu_over_tcp the rest of a forwarded answer has the "
            "time-out again";
    }
    return message;
}

}  // namespace detail

}  // namespace scada::driver
