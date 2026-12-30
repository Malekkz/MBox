#include "handover.h"

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/io/binding.h"
#include "scada/io/profile.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::io::detail {
namespace {

using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledOutput;
using driver::CompiledPoint;
using driver::LineChange;
using driver::LineChangeKind;

// A point of a channel by its index within it: its device and itself; both
// null past the end.
struct PlacedPoint {
    const CompiledDevice* device = nullptr;
    const CompiledPoint* point = nullptr;
};

PlacedPoint placed(const CompiledChannel& channel, std::size_t index) noexcept {
    for (const CompiledDevice& device : channel.devices) {
        if (index < device.points.size()) {
            return {.device = &device, .point = &device.points[index]};
        }
        index -= device.points.size();
    }
    return {};
}

// The index within the channel of the first point of device `device`.
std::size_t first_of(const CompiledChannel& channel,
                     std::size_t device) noexcept {
    std::size_t first = 0;
    for (std::size_t each = 0; each < device && each < channel.devices.size();
         ++each) {
        first += channel.devices[each].points.size();
    }
    return first;
}

// Whether the point `index` of `channel` holds an output's feedback (CS 7.2),
// whose `bias` is then part of what its level means.
bool feedback_input(const CompiledChannel& channel,
                    std::size_t index) noexcept {
    for (std::size_t device = 0; device < channel.devices.size(); ++device) {
        for (const CompiledOutput& output : channel.devices[device].outputs) {
            const std::size_t first =
                first_of(channel, output.feedback_device.value_or(device));
            const std::span<const std::uint32_t> points =
                std::span(output.feedback_points)
                    .first(std::min<std::size_t>(
                        output.feedback_count, output.feedback_points.size()));
            for (const std::uint32_t point : points) {
                if (first + point == index) {
                    return true;
                }
            }
        }
    }
    return false;
}

// The binding of a point that has a line: of an enabled device (3.5).
const PointBinding* line_of(const PlacedPoint& placed_point) noexcept {
    if (placed_point.device == nullptr || !placed_point.device->enabled) {
        return nullptr;
    }
    return point_binding(*placed_point.point);
}

// Whether two channels' lines can be the same physical lines: the same
// backend, and the same chip (`gpio`) or device (`iio`).
bool same_lines(const CompiledChannel& old,
                const CompiledChannel& next) noexcept {
    const ChannelBinding* before = channel_binding(old);
    const ChannelBinding* after = channel_binding(next);
    return before != nullptr && after != nullptr &&
           before->backend == after->backend && before->chip == after->chip &&
           before->device == after->device;
}

// Whether two points' keys name the same line: a digital `line` in the same
// form (by name, or by offset), or the same analog `channel`.
bool same_line(const PointBinding& before, const PointBinding& after) noexcept {
    if (before.digital != after.digital) {
        return false;
    }
    if (!before.digital) {
        return before.analog_channel == after.analog_channel;
    }
    if (before.line_name.empty() != after.line_name.empty()) {
        return false;  // an offset and a name: not known to be one line
    }
    return before.line_name.empty() ? before.line_offset == after.line_offset
                                    : before.line_name == after.line_name;
}

bool same_profile(const Profile& before, const Profile& after) noexcept {
    return before.type == after.type && before.value == after.value &&
           before.min == after.min && before.max == after.max &&
           before.period_ns == after.period_ns &&
           before.phase_ns == after.phase_ns && before.duty == after.duty &&
           before.seed == after.seed;
}

// Every key of a line but those of its identity.
bool same_settings(const PointBinding& before,
                   const PointBinding& after) noexcept {
    return before.bias == after.bias &&
           before.debounce_ns == after.debounce_ns &&
           before.filter_ns == after.filter_ns &&
           before.clamp_min == after.clamp_min &&
           before.clamp_max == after.clamp_max &&
           same_profile(before.profile, after.profile);
}

// What point `index` of `next` keeps of `old`.
LineChange classify_point(const CompiledChannel& old,
                          const CompiledChannel& next,
                          std::size_t index) noexcept {
    const PointBinding* after = line_of(placed(next, index));
    if (after == nullptr) {
        return {};
    }
    const std::size_t old_points = points_of(old);
    for (std::size_t each = 0; each < old_points; ++each) {
        const PointBinding* before = line_of(placed(old, each));
        if (before == nullptr || !same_line(*before, *after)) {
            continue;
        }
        const auto old_point = static_cast<std::uint32_t>(each);
        // The pull of an output line defines "off" where it is open-drain
        // or keeps its bias in output mode; that of a feedback input, what
        // the feedback reads (SCADA's review of PR 655): REPLACE.
        const bool pull_counts = after->direction == Direction::OUTPUT ||
                                 feedback_input(old, each) ||
                                 feedback_input(next, index);
        if (before->direction != after->direction ||
            before->active_low != after->active_low ||
            (pull_counts && before->bias != after->bias)) {
            return {.kind = LineChangeKind::REPLACE, .old_point = old_point};
        }
        return {.kind = same_settings(*before, *after)
                            ? LineChangeKind::SAME
                            : LineChangeKind::RECONFIGURE,
                .old_point = old_point};
    }
    return {};
}

}  // namespace

std::size_t points_of(const CompiledChannel& channel) noexcept {
    std::size_t points = 0;
    for (const CompiledDevice& device : channel.devices) {
        points += device.points.size();
    }
    return points;
}

void classify_lines(const CompiledChannel& old, const CompiledChannel& next,
                    std::span<LineChange> out) noexcept {
    // An `out` not sized to `next` is the caller's mistake: no line is
    // kept then (DI 13.5's precondition).
    const bool lines = same_lines(old, next) && out.size() == points_of(next);
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = lines ? classify_point(old, next, index) : LineChange{};
    }
}

}  // namespace scada::io::detail
