// The compile step's outputs (configuration schemas 7.1, 7.2, 13.3; driver
// interface contract 8; D-185, slice 8a-2c-1).

#include "compile_outputs.h"

#include "binding.h"
#include "compile_reader.h"
#include "scada/common/large_allocator.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/conf/scalar.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <charconv>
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
#include <system_error>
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
// CS 7.2: `refresh` from 1 s to 1 d; `on_control_loss.after` from 0 s to
// 10 min; `failsafe_retry` from 1 s to 60 s; `failsafe_max_refusals` from
// 1 to 10; the latch (D-401): `latch_after` from 0 to 100, `latch_window`
// from 1 min to 1 d, `latch_clear_after` from 0 s to 1 d.
constexpr std::int64_t DAY_NS = 86'400 * SECOND_NS;
constexpr Range REFRESH_RANGE{.lo = SECOND_NS, .hi = DAY_NS};
constexpr Range AFTER_RANGE{.lo = 0, .hi = 600 * SECOND_NS};
constexpr Range RETRY_RANGE{.lo = SECOND_NS, .hi = 60 * SECOND_NS};
constexpr Range REFUSALS_RANGE{.lo = 1, .hi = 10};
constexpr Range LATCH_AFTER_RANGE{.lo = 0, .hi = 100};
constexpr Range LATCH_WINDOW_RANGE{.lo = 60 * SECOND_NS, .hi = DAY_NS};
constexpr Range LATCH_CLEAR_RANGE{.lo = 0, .hi = DAY_NS};
constexpr std::uint8_t PATTERN_BITS = 64;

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
            const LargeVector<CompiledPoint>& points =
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

// A fail-safe action word of the expanded file's table (CS 7.2):
// `release` only where `with_release`.
std::optional<FailSafeAction> action_of(std::string_view word,
                                        bool with_release) {
    if (word == "hold") {
        return FailSafeAction::HOLD;
    }
    if (word == "safe") {
        return FailSafeAction::SAFE;
    }
    if (word == "release" && with_release) {
        return FailSafeAction::RELEASE;
    }
    return std::nullopt;
}

// A duration of the table in nanoseconds, within `range`.
std::optional<std::int64_t> table_duration(std::string_view text, Range range) {
    const std::optional<std::uint64_t> millis = conf::parse_duration_ms(text);
    if (!millis ||
        *millis > static_cast<std::uint64_t>(range.hi / MILLISECOND_NS)) {
        return std::nullopt;
    }
    const auto nanos = static_cast<std::int64_t>(*millis) * MILLISECOND_NS;
    if (nanos < range.lo) {
        return std::nullopt;
    }
    return nanos;
}

// A whole number of the table within `range`, or nothing.
std::optional<std::int64_t> table_count(std::string_view text, Range range) {
    std::int64_t value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} ||
        end != text.data() + text.size() || value < range.lo ||
        value > range.hi) {
        return std::nullopt;
    }
    return value;
}

// The actions of a fail-safe entry, its delay, retry, refusals and latch;
// nothing when any is outside the contract (the loader already refuses
// them: a second line).
std::optional<OutputFailSafe> actions_of(const conf::FailSafeActions& entry) {
    const std::optional<FailSafeAction> shutdown =
        action_of(entry.on_shutdown, true);
    const std::optional<FailSafeAction> control_loss =
        action_of(entry.on_control_loss, true);
    const std::optional<FailSafeAction> generation =
        action_of(entry.on_generation_change, false);
    const std::optional<std::int64_t> retry =
        table_duration(entry.failsafe_retry, RETRY_RANGE);
    const std::optional<std::int64_t> refusals =
        table_count(entry.failsafe_max_refusals, REFUSALS_RANGE);
    const std::optional<std::int64_t> latch =
        table_count(entry.latch_after, LATCH_AFTER_RANGE);
    const std::optional<std::int64_t> window =
        table_duration(entry.latch_window, LATCH_WINDOW_RANGE);
    const std::optional<std::int64_t> clear =
        table_duration(entry.latch_clear_after, LATCH_CLEAR_RANGE);
    if (!shutdown || !control_loss || !generation || !retry || !refusals ||
        !latch || !window || !clear ||
        (*control_loss == FailSafeAction::HOLD && *latch != 0)) {
        return std::nullopt;
    }
    std::int64_t after = 0;
    if (!entry.control_loss_after.empty()) {
        const std::optional<std::int64_t> given =
            table_duration(entry.control_loss_after, AFTER_RANGE);
        if (!given) {
            return std::nullopt;
        }
        after = *given;
    } else if (*control_loss != FailSafeAction::HOLD) {
        return std::nullopt;  // `safe` and `release` give their delay
    }
    return OutputFailSafe{.on_shutdown = *shutdown,
                          .on_control_loss = *control_loss,
                          .on_generation_change = *generation,
                          .control_loss_after_ns = after,
                          .retry_ns = *retry,
                          .max_refusals = static_cast<std::uint8_t>(*refusals),
                          .latch_after = static_cast<std::uint8_t>(*latch),
                          .latch_window_ns = *window,
                          .latch_clear_after_ns = *clear};
}

bool uses(const OutputFailSafe& data, FailSafeAction action) {
    return data.on_shutdown == action || data.on_control_loss == action ||
           data.on_generation_change == action;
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
                 std::span<const conf::OutputAuthority> authority,
                 std::span<const conf::FailSafeActions> fail_safe,
                 const Binding& binding) {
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
                !lists_fit(place.node, *output) ||
                !shape_writable(place.node, *output, point, binding) ||
                !invert_without_encoding(place.node, *output, point, binding)) {
                continue;
            }
            output->raw_width = point.rules.raw_width;
            limits(place.node, *output, point);
            feedback(place, *output);
            area(place, authority, *output);
            fail_safe_of(place, fail_safe, point, *output);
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

    // A setpoint, and a single without `on` and `off` encodings, send the
    // request's value list, which writes the target whole: its raw shape
    // must be one the protocol can write (8.4; `check_writable_outputs`,
    // D-181). A bit or a field of a register is written only through an
    // encoding. The same refusal at the start and in the check mode (the
    // review of 8a-4, Q3).
    // `invert` and an explicit write encoding (CS A.5: `value`, `values`,
    // `on` and `off`, `mask`) exclude each other (#136 c69, D-363): an
    // encoding states the pattern of each commanded value, so `invert`
    // would either be ignored or change a pattern written as it stands.
    // A frame protocol's lists are the encoding's: a target written with
    // no encoding carries only the value list. A HAL's lists are its own
    // (one write of the line), never an encoding the file gave.
    bool invert_without_encoding(conf::NodeId node,
                                 const CompiledOutput& output,
                                 const CompiledPoint& point,
                                 const Binding& binding) {
        if (!point.rules.invert || binding.frame_protocol() == nullptr ||
            (output.on.size == 0 && output.off.size == 0)) {
            return true;
        }
        reader_->refuse(FRAMEWORK_REFUSAL_INVERT_ENCODING,
                        reader_->child(node, "target").value_or(node),
                        "output " + output.name + ": target " + point.name +
                            " has invert: true and an explicit write "
                            "encoding; give one or the other");
        return false;
    }

    bool shape_writable(conf::NodeId node, const CompiledOutput& output,
                        const CompiledPoint& point, const Binding& binding) {
        if (!sends_value_list(output) || binding.writable_shape(point)) {
            return true;
        }
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE,
                        reader_->child(node, "target").value_or(node),
                        "the target cannot be written without an encoding "
                        "(8.4)");
        return false;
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

    // The fail-safe data (CS 7.2, 7.4; DI 8.12, 8.13): the entry of the
    // fail-safe table at the output's place in `outputs`, which must name
    // it; `refresh`; and the orders of `safe_state` and `limits.release`,
    // computed as a request's (`fixed_order`). An action whose order
    // cannot be sent is refused (CF-643). On any refusal the data stays
    // NOT_COMPILED.
    void fail_safe_of(const OutputPlace& place,
                      std::span<const conf::FailSafeActions> table,
                      const CompiledPoint& point, CompiledOutput& output) {
        if (place.item >= table.size() ||
            table[place.item].output != output.name) {
            reader_->refuse(
                FRAMEWORK_REFUSAL_VALUE, place.node,
                "the fail-safe table does not pair with output " + output.name);
            return;
        }
        std::optional<OutputFailSafe> made = actions_of(table[place.item]);
        if (!made) {
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, place.node,
                            "the fail-safe entry of output " + output.name +
                                " is outside the contract");
            return;
        }
        if (const std::optional<conf::NodeId> refresh =
                reader_->child(place.node, "refresh")) {
            // CF-714: a setpoint's only, never with `sbo` (a refresh never
            // acts on a selected output, D-184) nor on an `nvm` target.
            if (output.kind != OutputKind::SETPOINT) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *refresh,
                                "`refresh` is for a setpoint (CF-714)");
                return;
            }
            if (output.model == ControlModel::SBO) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *refresh,
                                "`refresh` is not for an sbo output (CF-714)");
                return;
            }
            if (point.nvm) {
                reader_->refuse(FRAMEWORK_REFUSAL_VALUE, *refresh,
                                "`refresh` is not for an nvm target (CF-714)");
                return;
            }
            const std::optional<std::int64_t> period =
                reader_->duration_at(*refresh, "refresh", REFRESH_RANGE);
            if (!period) {
                return;
            }
            made->refresh_ns = *period;
        }
        const std::optional<conf::NodeId> safe_state =
            reader_->child(place.node, "safe_state");
        if (!safe_state) {
            reader_->refuse(
                FRAMEWORK_REFUSAL_MISSING, place.node,
                "output " + output.name + " needs a safe_state (CF-710)");
            return;
        }
        bool readable = true;
        made->safe =
            safe_order(*safe_state, point, output, readable, made->safe_shown);
        if (const std::optional<conf::NodeId> limits =
                reader_->child(place.node, "limits")) {
            if (const std::optional<conf::NodeId> release =
                    reader_->child(*limits, "release")) {
                made->release = fixed_value_order(
                    *release, point, output, readable, made->release_shown);
            }
        }
        if (!readable) {
            return;
        }
        if (uses(*made, FailSafeAction::SAFE) && !made->safe) {
            reader_->refuse(FRAMEWORK_REFUSAL_FAIL_SAFE, *safe_state,
                            "output " + output.name +
                                " cannot send its safe_state (CF-643)");
            return;
        }
        if (uses(*made, FailSafeAction::RELEASE) && !made->release) {
            reader_->refuse(FRAMEWORK_REFUSAL_FAIL_SAFE, place.node,
                            "output " + output.name +
                                " cannot send its release value (CF-643)");
            return;
        }
        // `at_start` is the HAL's, compiled before (13.5; D-251).
        made->at_start = output.fail_safe.at_start;
        output.fail_safe = *made;
    }

    // The order of a `safe_state`: none for `hold`; `off` and `on` for a
    // single (false, true) and a double (1 open, 2 closed); `{ value }` or
    // `{ raw }` for a setpoint. A form of another kind clears `readable`.
    // `shown` gets what the target's tag shows after its OK write.
    std::optional<OrderChoice> safe_order(conf::NodeId node,
                                          const CompiledPoint& point,
                                          const CompiledOutput& output,
                                          bool& readable, TagValue& shown) {
        const conf::Document& document = reader_->document();
        if (document.kind(node) != NodeKind::SCALAR) {
            return fixed_value_order(node, point, output, readable, shown);
        }
        const std::string_view word = document.text(node);
        if (word == "hold") {
            return std::nullopt;
        }
        const bool turned_on = word == "on";
        if (!turned_on && word != "off") {
            readable = false;
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "a safe_state is off, on, hold, { value } or "
                            "{ raw }");
            return std::nullopt;
        }
        if (output.kind == OutputKind::SINGLE) {
            return shown_order(point, output, bool_value(turned_on), shown);
        }
        if (output.kind == OutputKind::DOUBLE) {
            return shown_order(
                point, output,
                int64_value(turned_on ? DOUBLE_CLOSED : DOUBLE_OPEN), shown);
        }
        readable = false;
        reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                        "off and on are a single's or a double's safe_state");
        return std::nullopt;
    }

    // The order of `{ value }` (in engineering units, converted as a
    // request's) or `{ raw }` (the pattern as it stands, in the target's
    // raw width), a setpoint's only. An order that cannot be sent is none;
    // a form of another kind clears `readable`.
    std::optional<OrderChoice> fixed_value_order(conf::NodeId node,
                                                 const CompiledPoint& point,
                                                 const CompiledOutput& output,
                                                 bool& readable,
                                                 TagValue& shown) {
        const std::optional<conf::NodeId> value = reader_->child(node, "value");
        const std::optional<conf::NodeId> raw = reader_->child(node, "raw");
        if (output.kind != OutputKind::SETPOINT ||
            value.has_value() == raw.has_value()) {
            readable = false;
            reader_->refuse(FRAMEWORK_REFUSAL_VALUE, node,
                            "a setpoint's safe or release value is "
                            "{ value } or { raw }");
            return std::nullopt;
        }
        if (value) {
            const std::optional<TagValue> engineering =
                reader_->value_at(*value, point.rules.tag_type);
            if (!engineering) {
                readable = false;
                return std::nullopt;
            }
            return shown_order(point, output, *engineering, shown);
        }
        const WriteRules rules = write_rules(point, output);
        const std::uint8_t width = rules.raw_width;
        const std::optional<std::uint64_t> pattern = raw_pattern(*raw, width);
        if (!pattern || !has_list(output, OrderList::VALUE)) {
            return std::nullopt;
        }
        const std::optional<RawValue> written =
            raw_from_pattern(rules.raw_kind, width, *pattern);
        if (!written) {
            return std::nullopt;
        }
        const std::optional<TagValue> back = read_back_value(point, *written);
        if (!back) {
            return std::nullopt;
        }
        shown = *back;
        return OrderChoice{
            .list = OrderList::VALUE, .pattern = *pattern, .width = width};
    }

    // fixed_order, and in `shown` what an order of `value` shows on OK.
    static std::optional<OrderChoice> shown_order(const CompiledPoint& point,
                                                  const CompiledOutput& output,
                                                  const TagValue& value,
                                                  TagValue& shown) {
        const std::optional<OrderChoice> choice =
            fixed_order(point, output, value);
        const std::optional<TagValue> after = shown_value(point, output, value);
        if (!choice || !after) {
            return std::nullopt;
        }
        shown = *after;
        return choice;
    }

    // A raw pattern (CS 2.3) that fits `width`: 0 to 2^w - 1, or a negative
    // value of at least -2^(w-1), as its two's complement in w bits.
    std::optional<std::uint64_t> raw_pattern(conf::NodeId node,
                                             std::uint8_t width) {
        if (width == 0 || width > PATTERN_BITS) {
            return std::nullopt;
        }
        const conf::Document& document = reader_->document();
        const std::uint64_t mask = width == PATTERN_BITS
                                       ? ~std::uint64_t{0}
                                       : (std::uint64_t{1} << width) - 1U;
        if (const Result<std::uint64_t> whole = conf::to_uint64(document, node);
            whole.ok()) {
            return whole.value() <= mask
                       ? std::optional<std::uint64_t>{whole.value()}
                       : std::nullopt;
        }
        const Result<std::int64_t> negative = conf::to_int64(document, node);
        if (!negative.ok() || negative.value() >= 0) {
            return std::nullopt;
        }
        const std::int64_t lowest =
            width == PATTERN_BITS ? std::numeric_limits<std::int64_t>::min()
                                  : -(std::int64_t{1} << (width - 1U));
        if (negative.value() < lowest) {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(negative.value()) & mask;
    }

    Reader* reader_;
    CompiledConfig* out_;
    TagPlaces tags_;
};

}  // namespace

std::optional<TagValue> read_back_value(const CompiledPoint& point,
                                        const RawValue& raw) {
    // A STRING value's text would live in this function's own state,
    // freed on return (#415).
    if (point.rules.tag_type == tag::TagType::STRING) {
        return std::nullopt;
    }
    PointState state;
    init_point_state(state, point.rules.tag_type);
    reset_point_state(state, point.rules.tag_type, 0);
    ProcessedSample processed{};
    process_sample(point.rules, state,
                   RawSample{.outcome = Outcome::VALUE, .raw = raw}, {},
                   SampleTimes{}, processed);
    return processed.tag.value;
}

std::vector<OutputPlace> place_outputs(Reader& reader, conf::NodeId root,
                                       CompiledConfig& out) {
    return OutputCompiler(reader, out).place(root);
}

void compile_outputs(Reader& reader, std::span<const OutputPlace> places,
                     std::span<const conf::OutputAuthority> authority,
                     std::span<const conf::FailSafeActions> fail_safe,
                     const Binding& binding, CompiledConfig& out) {
    OutputCompiler(reader, out).compile(places, authority, fail_safe, binding);
}

}  // namespace scada::driver::detail
