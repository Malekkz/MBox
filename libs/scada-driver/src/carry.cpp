#include "scada/driver/carry.h"
#include "scada/driver/carry_types.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/reload.h"

#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace scada::driver {
namespace {

Result<ChannelCarry> build(const ReloadPlan& plan, std::size_t index,
                           const CompiledChannel& old,
                           const CompiledChannel& now) {
    if (plan.refusal || index >= plan.channels.size()) {
        return Status{StatusCode::INVALID_ARGUMENT, "no plan of the channel"};
    }
    const ChannelPlan& channel = plan.channels[index];
    if (channel.devices.size() != now.devices.size() ||
        old.devices.size() != now.devices.size()) {
        return Status{StatusCode::INVALID_ARGUMENT,
                      "the plan does not pair with the channels"};
    }
    ChannelCarry carry;
    carry.reconnect = channel.reconnect;
    carry.devices.resize(now.devices.size());
    carry.device_to.assign(old.devices.size(), NOT_CARRIED);
    carry.outputs.resize(old.devices.size());
    for (std::size_t device = 0; device < old.devices.size(); ++device) {
        carry.outputs[device].resize(old.devices[device].outputs.size());
    }
    for (const DevicePlan& device : channel.devices) {
        if (device.new_index >= now.devices.size() ||
            device.old_index >= old.devices.size() ||
            device.point_from.size() !=
                now.devices[device.new_index].points.size()) {
            return Status{StatusCode::INVALID_ARGUMENT,
                          "the plan does not pair with the devices"};
        }
        carry.devices[device.new_index] = DeviceCarry{
            .from = device.old_index,
            .reset = device.reset || device.enable != EnableChange::NONE,
            .point_from = device.point_from};
        carry.device_to[device.old_index] = device.new_index;
    }
    for (const OutputPlan& output : plan.outputs) {
        if (output.old_place.channel != channel.old_index) {
            continue;
        }
        const OutputAt& from = output.old_place;
        if (from.device >= carry.outputs.size() ||
            from.output >= carry.outputs[from.device].size()) {
            return Status{StatusCode::INVALID_ARGUMENT,
                          "the plan does not pair with the outputs"};
        }
        OutputMove& move = carry.outputs[from.device][from.output];
        if (output.new_place.channel == channel.new_index) {
            move.device = output.new_place.device;
            move.output = output.new_place.output;
            move.ends = output.ends;
        }
        // Moved to another channel: its target changed, so `ends` is set;
        // the move stays NOT_CARRIED.
    }
    carry.group_from.assign(now.poll_groups.size(), NOT_CARRIED);
    for (std::size_t group = 0; group < now.poll_groups.size(); ++group) {
        for (std::size_t before = 0; before < old.poll_groups.size();
             ++before) {
            if (old.poll_groups[before].name == now.poll_groups[group].name) {
                carry.group_from[group] = static_cast<std::uint32_t>(before);
                break;
            }
        }
    }
    return carry;
}

}  // namespace

Result<ChannelCarry> channel_carry(const ReloadPlan& plan, std::size_t index,
                                   const CompiledChannel& old,
                                   const CompiledChannel& now) noexcept {
    try {
        return build(plan, index, old, now);
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

}  // namespace scada::driver
