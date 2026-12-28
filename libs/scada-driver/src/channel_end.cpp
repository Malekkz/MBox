#include "channel_end.h"

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/reload.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

// What an output drives, by the names that hold across two files.
using Target = std::tuple<std::string_view, std::string_view, std::string_view>;

Target target_of(const CompiledConfig& config, const OutputAt& place) {
    const CompiledChannel& channel = config.channels[place.channel];
    const CompiledDevice& device = channel.devices[place.device];
    const std::uint32_t point = device.outputs[place.output].point;
    return {channel.name, device.name,
            point < device.points.size()
                ? std::string_view(device.points[point].name)
                : std::string_view()};
}

// Whether both outputs surely drive the same line. The framework cannot read
// the line in the backend's binding, so any other key of the output, its
// target point, its device or its channel that the reload would not apply
// live counts as another line: the safe side, for the simulator only (F1).
// Comparing the line itself (F3) comes before gpio and iio outputs are
// served (D-355).
bool same_line(const CompiledConfig& old, const OutputAt& before,
               const CompiledConfig& now, const OutputAt& after) {
    const CompiledChannel& old_channel = old.channels[before.channel];
    const CompiledChannel& new_channel = now.channels[after.channel];
    const CompiledDevice& old_device = old_channel.devices[before.device];
    const CompiledDevice& new_device = new_channel.devices[after.device];
    return target_of(old, before) == target_of(now, after) &&
           old_channel.digests.reset == new_channel.digests.reset &&
           old_device.digests.reset == new_device.digests.reset &&
           old_device.outputs[before.output].digest ==
               new_device.outputs[after.output].digest;
}

// Whether `channel` is run by a backend and enabled (D-334, 11.3).
bool runs(const CompiledChannel& channel) noexcept {
    return channel.enabled && channel.not_run.empty();
}

// A channel's points in one index, device by device, as a backend's
// `classify_change` counts them.
std::size_t points_of(const CompiledChannel& channel) noexcept {
    std::size_t points = 0;
    for (const CompiledDevice& device : channel.devices) {
        points += device.points.size();
    }
    return points;
}

// The index of point `point` of device `device` in that count.
std::size_t flat_point(const CompiledChannel& channel, std::size_t device,
                       std::size_t point) noexcept {
    std::size_t index = point;
    for (std::size_t each = 0; each < device; ++each) {
        index += channel.devices[each].points.size();
    }
    return index;
}

std::string_view name_of(const CompiledConfig& config, const OutputAt& place) {
    return config.channels[place.channel]
        .devices[place.device]
        .outputs[place.output]
        .name;
}

}  // namespace

std::vector<OutputAt> served_outputs(const CompiledConfig& config) {
    std::vector<OutputAt> out;
    for (std::uint32_t channel = 0; channel < config.channels.size();
         ++channel) {
        const CompiledChannel& each = config.channels[channel];
        if (!each.not_run.empty()) {
            continue;  // no backend carries it out (11.3)
        }
        for (std::uint32_t device = 0; device < each.devices.size(); ++device) {
            if (!each.enabled || !each.devices[device].enabled) {
                continue;
            }
            for (std::uint32_t output = 0;
                 output < each.devices[device].outputs.size(); ++output) {
                out.push_back(OutputAt{
                    .channel = channel, .device = device, .output = output});
            }
        }
    }
    return out;
}

std::vector<OutputAt> gone_outputs(const CompiledConfig& old,
                                   const CompiledConfig& now) {
    std::map<std::string_view, OutputAt> kept;
    for (const OutputAt& place : served_outputs(now)) {
        kept.emplace(name_of(now, place), place);
    }
    std::vector<OutputAt> gone;
    for (const OutputAt& place : served_outputs(old)) {
        const auto found = kept.find(name_of(old, place));
        if (found == kept.end() || !same_line(old, place, now, found->second)) {
            gone.push_back(place);
        }
    }
    return gone;
}

std::vector<OutputAt> gone_lines(const CompiledConfig& old,
                                 const CompiledConfig& now, const Hal& hal,
                                 std::vector<LineHandOver>& handovers) {
    handovers.clear();
    for (std::uint32_t next = 0; next < now.channels.size(); ++next) {
        const CompiledChannel& channel = now.channels[next];
        if (!runs(channel)) {
            continue;
        }
        const auto found = std::ranges::find(old.channels, channel.name,
                                             &CompiledChannel::name);
        if (found == old.channels.end() || !runs(*found)) {
            continue;
        }
        LineHandOver handover{
            .old_channel =
                static_cast<std::uint32_t>(found - old.channels.begin()),
            .new_channel = next,
            .changes = std::vector<LineChange>(points_of(channel))};
        hal.classify_change(*found, channel, handover.changes);
        handovers.push_back(std::move(handover));
    }
    // The old points, by channel and index, that an output of `now` keeps.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> kept;
    for (const LineHandOver& handover : handovers) {
        const CompiledChannel& channel = now.channels[handover.new_channel];
        for (std::size_t device = 0; device < channel.devices.size();
             ++device) {
            const CompiledDevice& each = channel.devices[device];
            if (!each.enabled) {
                continue;
            }
            for (const CompiledOutput& output : each.outputs) {
                const LineChange& change =
                    handover.changes[flat_point(channel, device, output.point)];
                if (change.kind != LineChangeKind::REPLACE &&
                    change.old_point != LineChange::NO_POINT) {
                    kept.emplace_back(handover.old_channel, change.old_point);
                }
            }
        }
    }
    std::vector<OutputAt> gone;
    for (const OutputAt& place : served_outputs(old)) {
        const CompiledChannel& channel = old.channels[place.channel];
        const auto point = static_cast<std::uint32_t>(flat_point(
            channel, place.device,
            channel.devices[place.device].outputs[place.output].point));
        if (std::ranges::find(kept, std::pair{place.channel, point}) ==
            kept.end()) {
            gone.push_back(place);
        }
    }
    return gone;
}

}  // namespace scada::driver::detail
