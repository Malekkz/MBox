#include "scada/io/io_hal.h"

#include "describe.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/io/binding.h"
#include "scada/io/profile.h"
#include "simulator.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace scada::io {

namespace {

using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledOutput;
using driver::CompiledPoint;
using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;

// A simulator channel's lines, in the process's own memory (DI 14 without
// `SCADA_IO_SIM_STATE`): the level of each output line, by the point's
// index within the channel, and the time of the open, which `t` of B.3
// counts from.
struct SimulatorChannel final : HalChannelState {
    std::int64_t opened_ns = 0;
    std::vector<std::uint8_t> levels;
};

// The level an output's `safe_state` writes on a line: ON is high, OFF
// low, a VALUE its low bit.
bool safe_level(const driver::OrderChoice& choice) noexcept {
    if (choice.list == driver::OrderList::ON) {
        return true;
    }
    if (choice.list == driver::OrderList::OFF) {
        return false;
    }
    return (choice.pattern & 1U) != 0;
}

// The point at `index` within `channel` (13.5: the channel's devices in
// order, then each device's points); null past the last.
SCADA_RT const CompiledPoint* point_at(const CompiledChannel& channel,
                                       std::uint32_t index) noexcept {
    std::size_t rest = index;
    for (const CompiledDevice& device : channel.devices) {
        if (rest < device.points.size()) {
            return &device.points[rest];
        }
        rest -= device.points.size();
    }
    return nullptr;
}

SCADA_RT bool simulated(const CompiledChannel& channel) noexcept {
    const ChannelBinding* binding = channel_binding(channel);
    return binding != nullptr && binding->backend == Backend::SIMULATOR;
}

// The writes of either call: each level stored, REFUSED for a write that
// names no output line of the channel.
SCADA_RT HalStatus store(const CompiledChannel& channel, HalChannelState& state,
                         std::span<const HalWrite> writes,
                         std::span<HalWriteResult> results) noexcept {
    auto* lines = dynamic_cast<SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(channel) ||
        results.size() != writes.size()) {
        return HalStatus::FAILED;
    }
    for (std::size_t each = 0; each < writes.size(); ++each) {
        const HalWrite& write = writes[each];
        const CompiledPoint* point = point_at(channel, write.point);
        const PointBinding* line =
            point != nullptr ? point_binding(*point) : nullptr;
        if (line == nullptr || !line->digital ||
            line->direction != Direction::OUTPUT ||
            write.point >= lines->levels.size()) {
            results[each] = HalWriteResult::REFUSED;
            continue;
        }
        lines->levels[write.point] =
            static_cast<std::uint8_t>((write.value.number_u & 1U) != 0);
        results[each] = HalWriteResult::OK;
    }
    return HalStatus::OK;
}

// Each output's `at_start`: `safe` at its safe state; `hold` keeps the
// level found, 0 in a channel's fresh private memory.
void place_at_start(const CompiledChannel& channel, SimulatorChannel& lines) {
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            const std::size_t index = first + output.point;
            if (output.point < device.points.size() &&
                index < lines.levels.size() && output.held.empty() &&
                output.fail_safe.at_start == driver::AtStart::SAFE &&
                output.fail_safe.safe.has_value()) {
                lines.levels[index] = static_cast<std::uint8_t>(
                    safe_level(*output.fail_safe.safe));
            }
        }
        first += device.points.size();
    }
}

}  // namespace

std::optional<bool> detail::simulator_level(const HalChannelState& state,
                                            std::uint32_t point) noexcept {
    const auto* lines = dynamic_cast<const SimulatorChannel*>(&state);
    if (lines == nullptr || point >= lines->levels.size()) {
        return std::nullopt;
    }
    return lines->levels[point] != 0;
}

const ChannelBinding* channel_binding(
    const driver::CompiledChannel& channel) noexcept {
    return dynamic_cast<const ChannelBinding*>(channel.protocol.get());
}

const PointBinding* point_binding(const driver::CompiledPoint& point) noexcept {
    return dynamic_cast<const PointBinding*>(point.protocol.get());
}

Status IoHal::describe_channels(const driver::DriverConfig& config,
                                driver::CompiledConfig& out,
                                driver::ConfigErrors& errors) const noexcept {
    try {
        return detail::describe(config, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

HalStatus IoHal::open_channel(
    const CompiledChannel& channel,
    std::unique_ptr<HalChannelState>& state) const noexcept {
    if (!simulated(channel)) {
        return HalStatus::FAILED;  // its backend is not in this build
    }
    try {
        auto lines = std::make_unique<SimulatorChannel>();
        std::size_t points = 0;
        for (const CompiledDevice& device : channel.devices) {
            points += device.points.size();
        }
        lines->levels.assign(points, 0);
        place_at_start(channel, *lines);
        lines->opened_ns = clock_->monotonic_ns();
        state = std::move(lines);
    } catch (const std::bad_alloc&) {
        return HalStatus::FAILED;  // nothing was requested
    }
    return HalStatus::OK;
}

void IoHal::close_channel(const CompiledChannel& /*channel*/,
                          HalChannelState& /*state*/) const noexcept {
    // The private memory goes with the state, which the framework frees.
}

SCADA_RT HalStatus IoHal::read_inputs(const CompiledChannel& channel,
                                      HalChannelState& state,
                                      driver::SampleSink& out) const noexcept {
    const auto* lines = dynamic_cast<const SimulatorChannel*>(&state);
    if (lines == nullptr || !simulated(channel)) {
        return HalStatus::FAILED;
    }
    const std::int64_t elapsed = clock_->monotonic_ns() - lines->opened_ns;
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            const std::uint32_t this_point = index++;
            const PointBinding* binding = point_binding(point);
            if (binding == nullptr || binding->direction == Direction::OUTPUT) {
                continue;
            }
            const double value = profile_value(binding->profile, elapsed);
            const driver::RawValue raw = binding->digital
                                             ? driver::raw_bool(value != 0)
                                             : driver::raw_float64(value);
            (void)out.add(this_point,
                          driver::RawSample{.outcome = driver::Outcome::VALUE,
                                            .raw = raw});
        }
    }
    return HalStatus::OK;
}

SCADA_RT HalStatus
IoHal::write_outputs(const CompiledChannel& channel, HalChannelState& state,
                     std::span<const HalWrite> writes,
                     std::span<HalWriteResult> results) const noexcept {
    return store(channel, state, writes, results);
}

SCADA_RT HalStatus
IoHal::set_safe_state(const CompiledChannel& channel, HalChannelState& state,
                      std::span<const HalWrite> writes,
                      std::span<HalWriteResult> results) const noexcept {
    return store(channel, state, writes, results);
}

}  // namespace scada::io
