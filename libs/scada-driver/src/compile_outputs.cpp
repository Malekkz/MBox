// The compile step's outputs (configuration schemas 7.1, 7.2, 13.3; driver
// interface contract 8; D-185, slice 8a-2c-1).

#include "compile_outputs.h"

#include "compile_reader.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t SECOND_NS = 1'000'000'000;
constexpr std::int64_t MILLISECOND_NS = 1'000'000;
// CS 7.2: `select_timeout` from 1 s to 60 s; `feedback.settle` at least
// 1 ms.
constexpr Range SELECT_TIMEOUT_RANGE{.lo = SECOND_NS, .hi = 60 * SECOND_NS};
constexpr Range SETTLE_RANGE{.lo = MILLISECOND_NS,
                             .hi = std::numeric_limits<std::int64_t>::max()};

// A point of the file by its tag name, `<device>.<point>`, or the point
// that holds a named bit (`<device>.<bit>`, CS 5.4).
struct TagPlace {
    std::size_t channel = 0;
    std::size_t device = 0;
    std::uint32_t point = 0;
    bool bit = false;
};

// The file's points by tag name, without a copy of every name: devices by
// name, and the points of a device sorted by name once one is asked for,
// as views into the compiled names (the memory of the worst tree, D-185).
// A device name may hold dots (CS 2.1), so each dot of a tag name is tried
// as the end of the device's. The points the framework added for identity
// checks (`#identify.<n>`) are not tags; a named bit is a tag of the
// point that holds it.
class TagPlaces {
public:
    explicit TagPlaces(const CompiledConfig& out) : out_(&out) {
        for (std::size_t channel = 0; channel < out.channels.size();
             ++channel) {
            const std::vector<CompiledDevice>& devices =
                out.channels[channel].devices;
            for (std::size_t device = 0; device < devices.size(); ++device) {
                devices_.emplace(devices[device].name,
                                 std::pair{channel, device});
            }
        }
    }

    std::optional<TagPlace> find(std::string_view tag) {
        for (std::size_t dot = tag.find('.'); dot != std::string_view::npos;
             dot = tag.find('.', dot + 1)) {
            const auto device = devices_.find(tag.substr(0, dot));
            if (device == devices_.end()) {
                continue;
            }
            const auto [channel, index] = device->second;
            const std::vector<Named>& points = points_of(channel, index);
            const std::string_view name = tag.substr(dot + 1);
            const auto found = std::ranges::lower_bound(
                points, name, std::less<>{}, &Named::name);
            if (found != points.end() && found->name == name) {
                return TagPlace{.channel = channel,
                                .device = index,
                                .point = found->point,
                                .bit = found->bit};
            }
        }
        return std::nullopt;
    }

private:
    struct Named {
        std::string_view name;
        std::uint32_t point = 0;
        bool bit = false;
    };

    const std::vector<Named>& points_of(std::size_t channel,
                                        std::size_t device) {
        const auto [entry, made] =
            indexed_.try_emplace(std::pair{channel, device});
        if (made) {
            const std::vector<CompiledPoint>& points =
                out_->channels[channel].devices[device].points;
            entry->second.reserve(points.size());
            for (std::size_t point = 0; point < points.size(); ++point) {
                const auto index = static_cast<std::uint32_t>(point);
                if (points[point].rules.has_tag) {
                    entry->second.push_back(
                        Named{.name = points[point].name, .point = index});
                }
                for (const BitRule& bit : points[point].rules.bits) {
                    entry->second.push_back(
                        Named{.name = bit.name, .point = index, .bit = true});
                }
            }
            std::ranges::sort(entry->second, std::less<>{}, &Named::name);
        }
        return entry->second;
    }

    const CompiledConfig* out_;
    std::map<std::string_view, std::pair<std::size_t, std::size_t>, std::less<>>
        devices_;
    std::map<std::pair<std::size_t, std::size_t>, std::vector<Named>> indexed_;
};

// `low` is not above `high`. A NaN bound is left to the check, which
// refuses every value against it (fail closed).
bool in_order(const TagValue& low, const TagValue& high) {
    return compare_values(low, high) != ValueOrder::GREATER;
}

std::optional<OutputKind> kind_of(std::string_view word) {
    if (word == "single" || word == "latch") {
        return OutputKind::SINGLE;  // `latch` behaves as `single` (CS 7.2)
    }
    if (word == "double") {
        return OutputKind::DOUBLE;
    }
    if (word == "setpoint") {
        return OutputKind::SETPOINT;
    }
    if (word == "step") {
        return OutputKind::STEP;
    }
    if (word == "pulse") {
        return OutputKind::PULSE;
    }
    if (word == "trigger") {
        return OutputKind::TRIGGER;
    }
    return std::nullopt;
}

// The tag type a kind's requests carry (CS 7.2; DI 8.3): BOOL for a
// single, a pulse and a trigger, INT64 for a double and a step; a setpoint
// takes the target's own type.
bool target_type_fits(OutputKind kind, tag::TagType type) {
    switch (kind) {
        case OutputKind::SINGLE:
        case OutputKind::PULSE:
        case OutputKind::TRIGGER:
            return type == tag::TagType::BOOL;
        case OutputKind::DOUBLE:
        case OutputKind::STEP:
            return type == tag::TagType::INT64;
        case OutputKind::SETPOINT:
            return type != tag::TagType::STRING;
    }
    return false;
}

class OutputCompiler {
public:
    OutputCompiler(Reader& reader, CompiledConfig& out)
        : reader_(&reader), out_(&out), tags_(out) {}

    std::vector<OutputPlace> place(conf::NodeId root) {
        std::vector<OutputPlace> places;
        std::map<std::pair<std::size_t, std::size_t>, std::set<std::uint32_t>>
            taken;
        std::size_t item = 0;
        for (const conf::NodeId node : reader_->items(root, "outputs")) {
            const std::size_t index = item++;
            const std::optional<TagPlace> target = target_of(node);
            const std::optional<OutputKind> kind = kind_at(node);
            if (!target || !kind) {
                continue;
            }
            if (!taken[{target->channel, target->device}]
                     .insert(target->point)
                     .second) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE,
                                reader_->child(node, "target").value_or(node),
                                "the target is another output's (CF-703)");
                continue;
            }
            std::vector<CompiledOutput>& outputs =
                out_->channels[target->channel].devices[target->device].outputs;
            places.push_back(OutputPlace{.node = node,
                                         .item = index,
                                         .channel = target->channel,
                                         .device = target->device,
                                         .output = outputs.size()});
            CompiledOutput& output = outputs.emplace_back();
            output.name = reader_->name(node, "an output");
            output.point = target->point;
            output.kind = *kind;
            const bool on_only_default =
                *kind == OutputKind::TRIGGER || *kind == OutputKind::PULSE;
            output.on_only = reader_->boolean(node, "on_only", on_only_default);
            output.model = reader_->boolean(node, "sbo", false)
                               ? ControlModel::SBO
                               : ControlModel::DIRECT;
            output.select_timeout_ns = reader_->duration(
                node, "select_timeout", DEFAULT_SELECT_TIMEOUT_NS,
                SELECT_TIMEOUT_RANGE);
        }
        return places;
    }

    void compile(std::span<const OutputPlace> places,
                 std::span<const conf::OutputAuthority> authority) {
        for (const OutputPlace& place : places) {
            CompiledOutput* output = placed(place);
            if (output == nullptr) {
                return;
            }
            const CompiledDevice& device =
                out_->channels[place.channel].devices[place.device];
            if (output->point >= device.points.size()) {
                refuse_changed(place.node);
                return;
            }
            const CompiledPoint& point = device.points[output->point];
            if (!target_writable(place.node, *output, point) ||
                !lists_fit(place.node, *output)) {
                continue;
            }
            output->raw_width = point.rules.raw_width;
            limits(place.node, *output, point);
            feedback(place, *output);
            area(place, authority, *output);
        }
    }

private:
    std::optional<TagPlace> target_of(conf::NodeId node) {
        const std::optional<conf::NodeId> target =
            reader_->child(node, "target");
        if (!target || reader_->document().kind(*target) != NodeKind::SCALAR) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, node,
                            "an output has no target");
            return std::nullopt;
        }
        const std::string_view name = reader_->document().text(*target);
        const std::optional<TagPlace> found = tags_.find(name);
        if (!found || found->bit) {
            reader_->refuse(FRAMEWORK_REFUSAL_TARGET, *target,
                            "no point of this driver is named \"" +
                                std::string(name) + "\"");
            return std::nullopt;
        }
        return found;
    }

    std::optional<OutputKind> kind_at(conf::NodeId node) {
        const std::optional<conf::NodeId> word = reader_->child(node, "kind");
        if (!word) {
            reader_->refuse(FRAMEWORK_REFUSAL_MISSING, node,
                            "an output has no kind");
            return std::nullopt;
        }
        const std::optional<OutputKind> kind =
            reader_->document().kind(*word) == NodeKind::SCALAR
                ? kind_of(reader_->document().text(*word))
                : std::nullopt;
        if (!kind) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *word,
                            "an output's kind is single, double, setpoint, "
                            "step, pulse or trigger");
        }
        return kind;
    }

    // The output at `place`, or none when the protocol changed the outputs
    // (refused).
    CompiledOutput* placed(const OutputPlace& place) {
        if (place.channel < out_->channels.size()) {
            CompiledChannel& channel = out_->channels[place.channel];
            if (place.device < channel.devices.size() &&
                place.output < channel.devices[place.device].outputs.size()) {
                return &channel.devices[place.device].outputs[place.output];
            }
        }
        refuse_changed(place.node);
        return nullptr;
    }

    void refuse_changed(conf::NodeId node) {
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "the protocol changed the outputs");
    }

    // A target the output can write (CS 7.2): `rw` or `wo` (CF-702), of
    // the kind's type, and of a shape the protocol can write, which no
    // `exponent_from` point is (CF-708).
    bool target_writable(conf::NodeId node, const CompiledOutput& output,
                         const CompiledPoint& point) {
        const conf::NodeId place =
            reader_->child(node, "target").value_or(node);
        if (point.access == Access::RO) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, place,
                            "the target is not rw or wo (CF-702)");
            return false;
        }
        if (!target_type_fits(output.kind, point.rules.tag_type)) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, place,
                            "the target's type does not fit the output's "
                            "kind (CF-702)");
            return false;
        }
        if (point.rules.exponent.has_value()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, place,
                            "a point with exponent_from is not writable "
                            "(CF-708)");
            return false;
        }
        return true;
    }

    // The lists of writes the output's kind needs (8.3, D-180), which the
    // protocol's `configure` compiled: `value` for a setpoint; for a single
    // `value`, or `on` (with `off` too, else the single is on-only); `on`
    // and, unless on-only, `off` for a double and a step; `on` for a pulse
    // and a trigger. An on-only output has no off value (CF-707).
    bool lists_fit(conf::NodeId node, CompiledOutput& output) {
        const bool has_value = output.value.size > 0;
        const bool has_on = output.on.size > 0;
        const bool has_off = output.off.size > 0;
        std::string_view missing;
        switch (output.kind) {
            case OutputKind::SETPOINT:
                missing = has_value ? "" : "value";
                break;
            case OutputKind::SINGLE:
                if (!has_value && !has_on) {
                    missing = "on";
                } else if (has_on && !has_off) {
                    output.on_only = true;  // an encoding of on alone
                }
                break;
            case OutputKind::DOUBLE:
            case OutputKind::STEP:
                if (!has_on) {
                    missing = "on";
                } else if (!has_off && !output.on_only) {
                    missing = "off";
                }
                break;
            case OutputKind::PULSE:
            case OutputKind::TRIGGER:
                missing = has_on ? "" : "on";
                break;
        }
        if (!missing.empty()) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "the protocol compiled no " + std::string(missing) +
                                " writes for output " + output.name);
            return false;
        }
        if (output.on_only && has_off) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "output " + output.name + " is on-only (CF-707)");
            return false;
        }
        return true;
    }

    // `limits` (CS 7.2): `min`, `max` and `ranges` in the target's type,
    // compared exactly (PR 193 M1); `rate`, which a `wo` target cannot
    // take (CF-724). `release` is the fail-safe slice's (8a-2c-2).
    void limits(conf::NodeId node, CompiledOutput& output,
                const CompiledPoint& point) {
        const std::optional<conf::NodeId> limits =
            reader_->child(node, "limits");
        if (!limits) {
            return;
        }
        const tag::TagType type = point.rules.tag_type;
        if (const std::optional<conf::NodeId> min =
                reader_->child(*limits, "min")) {
            output.limits.min = reader_->value_at(*min, type);
        }
        if (const std::optional<conf::NodeId> max =
                reader_->child(*limits, "max")) {
            output.limits.max = reader_->value_at(*max, type);
            if (output.limits.min && output.limits.max &&
                !in_order(*output.limits.min, *output.limits.max)) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *max,
                                "`max` is below `min`");
            }
        }
        for (const conf::NodeId range : reader_->items(*limits, "ranges")) {
            const std::span<const conf::NodeId> ends =
                reader_->document().items(range);
            if (ends.size() != 2) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, range,
                                "a range is [lo, hi]");
                continue;
            }
            const std::optional<TagValue> low =
                reader_->value_at(ends[0], type);
            const std::optional<TagValue> high =
                reader_->value_at(ends[1], type);
            if (low && high && !in_order(*low, *high)) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, range,
                                "a range's hi is below its lo");
            } else if (low && high) {
                output.limits.ranges.push_back(
                    ValueRange{.lo = *low, .hi = *high});
            }
        }
        if (const std::optional<conf::NodeId> rate =
                reader_->child(*limits, "rate")) {
            if (point.access == Access::WO) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *rate,
                                "a wo target has no rate reference (CF-724)");
                return;
            }
            const std::optional<double> per_second = reader_->decimal_at(*rate);
            if (!per_second || !(*per_second > 0.0)) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *rate,
                                "`rate` is a positive number");
                return;
            }
            output.limits.rate = per_second;
        }
    }

    // `feedback` (CS 7.2): a tag, `{ on, off }`, or `{ tag, within,
    // settle }`; `no_feedback` none. The read-back (8.10) needs the
    // feedback on this channel, on one device: otherwise there is none,
    // and feedback elsewhere waits for its own poll.
    void feedback(const OutputPlace& place, CompiledOutput& output) {
        const std::optional<conf::NodeId> node =
            reader_->child(place.node, "feedback");
        if (!node) {
            return;
        }
        std::vector<conf::NodeId> tags;
        if (reader_->document().kind(*node) == NodeKind::SCALAR) {
            tags.push_back(*node);
        } else if (const std::optional<conf::NodeId> tag =
                       reader_->child(*node, "tag")) {
            tags.push_back(*tag);
            if (const std::optional<conf::NodeId> settle =
                    reader_->child(*node, "settle")) {
                output.settle_ns =
                    reader_->duration_at(*settle, "settle", SETTLE_RANGE)
                        .value_or(0);
            }
        } else {
            for (const std::string_view side : {"on", "off"}) {
                if (const std::optional<conf::NodeId> named =
                        reader_->child(*node, side)) {
                    tags.push_back(*named);
                }
            }
        }
        std::optional<std::size_t> device;
        std::uint8_t count = 0;
        for (const conf::NodeId tag : tags) {
            const std::optional<TagPlace> found =
                reader_->document().kind(tag) == NodeKind::SCALAR
                    ? tags_.find(reader_->document().text(tag))
                    : std::nullopt;
            if (!found || found->channel != place.channel ||
                (device && *device != found->device)) {
                return;  // not all on one device of this channel: none
            }
            device = found->device;
            // Two bits of one word are one point to read back.
            if (count == 0 || output.feedback_points.at(0) != found->point) {
                output.feedback_points.at(count++) = found->point;
            }
        }
        if (!device) {
            return;
        }
        output.feedback_count = count;
        if (*device != place.device) {
            output.feedback_device = static_cast<std::uint32_t>(*device);
        }
    }

    // The area authority of the output (CS 7.1, 13.3): the entry of
    // `authority` at the output's place in `outputs`, which must name it.
    void area(const OutputPlace& place,
              std::span<const conf::OutputAuthority> authority,
              CompiledOutput& output) {
        if (place.item >= authority.size() ||
            authority[place.item].output != output.name) {
            reader_->refuse(
                FRAMEWORK_REFUSAL_VALUE, place.node,
                "the authority table does not pair with output " + output.name);
            return;
        }
        const conf::OutputAuthority& entry = authority[place.item];
        output.local_blocks_auto = entry.local_blocks_auto == "true";
        output.panel_input = entry.panel_input;
        output.panel_active = entry.panel_active != "false";
    }

    Reader* reader_;
    CompiledConfig* out_;
    TagPlaces tags_;
};

}  // namespace

std::vector<OutputPlace> place_outputs(Reader& reader, conf::NodeId root,
                                       CompiledConfig& out) {
    return OutputCompiler(reader, out).place(root);
}

void compile_outputs(Reader& reader, std::span<const OutputPlace> places,
                     std::span<const conf::OutputAuthority> authority,
                     CompiledConfig& out) {
    OutputCompiler(reader, out).compile(places, authority);
}

}  // namespace scada::driver::detail
