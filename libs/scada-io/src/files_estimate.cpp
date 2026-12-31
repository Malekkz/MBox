// The descriptor estimate (files_estimate.h).

#include "scada/io/files_estimate.h"

#include "scada/driver/compiled.h"
#include "scada/io/binding.h"

#if SCADA_IO_GPIO_V2
#include "gpio_backend.h"
#endif

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace scada::io {

namespace {

// A channel `IoHal::open_channel` opens: enabled and run (DI 11.3).
[[nodiscard]] bool opened(const driver::CompiledChannel& channel) noexcept {
    return channel.enabled && channel.not_run.empty() &&
           channel_binding(channel) != nullptr;
}

// One channel's own descriptors; the simulator state is the process's,
// counted once (`estimate_files`).
[[nodiscard]] std::uint64_t channel_descriptors(
    const driver::CompiledChannel& channel) {
    const ChannelBinding* binding = channel_binding(channel);
    if (!opened(channel)) {
        return 0;
    }
    switch (binding->backend) {
        case Backend::SIMULATOR:
            return 0;
        case Backend::GPIO: {
#if SCADA_IO_GPIO_V2
            const detail::GpioDescriptors gpio =
                detail::gpio_descriptors(channel);
            return gpio.input_requests + gpio.output_lines + gpio.chip;
#else
            return 0;  // not built: the channel is not run (D-345)
#endif
        }
        case Backend::IIO: {
            // One `_raw` attribute kept open per point of every enabled
            // device (`IioChannel::open_points`).
            std::uint64_t points = 0;
            for (const driver::CompiledDevice& device : channel.devices) {
                if (device.enabled) {
                    points += device.points.size();
                }
            }
            return points;
        }
    }
    return 0;
}

[[nodiscard]] bool simulates(const driver::CompiledConfig& config) noexcept {
    return std::ranges::any_of(
        config.channels, [](const driver::CompiledChannel& channel) {
            const ChannelBinding* binding = channel_binding(channel);
            return opened(channel) && binding->backend == Backend::SIMULATOR;
        });
}

[[nodiscard]] std::uint64_t command_descriptors(
    const driver::CompiledConfig& config) noexcept {
    const std::uint64_t sources = config.sources.size();
    if (sources == 0) {
        return 0;
    }
    // Per source: its own result queue, and up to 16 files of its command
    // queue; then the command thread, and one order link per channel.
    return (sources * (1 + QUEUE_FILES)) + COMMAND_DESCRIPTORS +
           config.channels.size();
}

}  // namespace

FileEstimate estimate_files(const driver::CompiledConfig* running,
                            const driver::CompiledConfig& next) {
    FileEstimate out;
    // Each channel by name, at the larger of its two counts.
    std::map<std::string, std::uint64_t, std::less<>> per_channel;
    const auto take = [&per_channel](const driver::CompiledConfig& config) {
        for (const driver::CompiledChannel& channel : config.channels) {
            std::uint64_t& slot = per_channel[channel.name];
            slot = std::max(slot, channel_descriptors(channel));
        }
    };
    take(next);
    out.commands = command_descriptors(next);
    bool simulator = simulates(next);
    if (running != nullptr) {
        take(*running);
        out.commands = std::max(out.commands, command_descriptors(*running));
        simulator = simulator || simulates(*running);
    }
    for (const auto& [name, count] : per_channel) {
        out.channels += count;
    }
    // The simulator state's one file, shared by every simulator channel.
    out.channels += simulator ? 1 : 0;
    return out;
}

}  // namespace scada::io
