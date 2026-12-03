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

// One move per device, point and output of `old`, each not carried yet.
CommandCarry empty_carry(const CompiledConfig& old) {
    CommandCarry carry;
    carry.devices.resize(old.channels.size());
    for (std::size_t channel = 0; channel < old.channels.size(); ++channel) {
        const CompiledChannel& before = old.channels[channel];
        carry.devices[channel].resize(before.devices.size());
        for (std::size_t device = 0; device < before.devices.size(); ++device) {
            CommandDeviceMove& move = carry.devices[channel][device];
            move.point_to.assign(before.devices[device].points.size(),
                                 NOT_CARRIED);
            move.outputs.resize(before.devices[device].outputs.size());
        }
    }
    return carry;
}

Status all_placed(const CommandCarry& carry) {
    for (const std::vector<CommandDeviceMove>& channel : carry.devices) {
        for (const CommandDeviceMove& device : channel) {
            if (device.channel == NOT_CARRIED) {
                return Status{StatusCode::INVALID_ARGUMENT,
                              "the plan leaves a device without a place"};
            }
            for (const CommandOutputMove& output : device.outputs) {
                if (output.channel == NOT_CARRIED) {
                    return Status{StatusCode::INVALID_ARGUMENT,
                                  "the plan leaves an output without a place"};
                }
            }
        }
    }
    return Status{};
}

Result<CommandCarry> build_command(const ReloadPlan& plan,
                                   const CompiledConfig& old,
                                   const CompiledConfig& now) {
    if (plan.refusal || plan.channels.size() != now.channels.size() ||
        old.channels.size() != now.channels.size()) {
        return Status{StatusCode::INVALID_ARGUMENT,
                      "the plan does not pair with the configurations"};
    }
    CommandCarry carry = empty_carry(old);
    for (const ChannelPlan& channel : plan.channels) {
        if (channel.old_index >= old.channels.size() ||
            channel.new_index >= now.channels.size()) {
            return Status{StatusCode::INVALID_ARGUMENT,
                          "the plan does not pair with the channels"};
        }
        const CompiledChannel& after = now.channels[channel.new_index];
        for (const DevicePlan& device : channel.devices) {
            if (device.old_index >= carry.devices[channel.old_index].size() ||
                device.new_index >= after.devices.size() ||
                device.point_from.size() !=
                    after.devices[device.new_index].points.size()) {
                return Status{StatusCode::INVALID_ARGUMENT,
                              "the plan does not pair with the devices"};
            }
            CommandDeviceMove& move =
                carry.devices[channel.old_index][device.old_index];
            move.channel = channel.new_index;
            move.device = device.new_index;
            move.reset = device.reset || device.enable != EnableChange::NONE;
            for (std::size_t point = 0; point < device.point_from.size();
                 ++point) {
                const std::uint32_t from = device.point_from[point];
                if (from >= move.point_to.size()) {
                    return Status{StatusCode::INVALID_ARGUMENT,
                                  "the plan does not pair with the points"};
                }
                move.point_to[from] = static_cast<std::uint32_t>(point);
            }
        }
    }
    for (const OutputPlan& output : plan.outputs) {
        const OutputAt& from = output.old_place;
        const OutputAt& into = output.new_place;
        if (from.channel >= carry.devices.size() ||
            from.device >= carry.devices[from.channel].size() ||
            from.output >=
                carry.devices[from.channel][from.device].outputs.size() ||
            into.channel >= now.channels.size() ||
            into.device >= now.channels[into.channel].devices.size() ||
            into.output >= now.channels[into.channel]
                               .devices[into.device]
                               .outputs.size()) {
            return Status{StatusCode::INVALID_ARGUMENT,
                          "the plan does not pair with the outputs"};
        }
        carry.devices[from.channel][from.device].outputs[from.output] =
            CommandOutputMove{.channel = into.channel,
                              .device = into.device,
                              .output = into.output,
                              .ends = output.ends,
                              .authority = output.authority};
    }
    // Every old device and output has its place: the take-over relies on
    // it, since an order a worker claimed for an object with none could not
    // be answered (the committee on PR 268).
    if (const Status placed = all_placed(carry); !placed.ok()) {
        return placed;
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

Result<CommandCarry> command_carry(const ReloadPlan& plan,
                                   const CompiledConfig& old,
                                   const CompiledConfig& now) noexcept {
    try {
        return build_command(plan, old, now);
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

}  // namespace scada::driver
