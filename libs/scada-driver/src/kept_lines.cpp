#include "kept_lines.h"

#include "channel_end.h"
#include "fail_safe.h"
#include "fail_safe_log.h"
#include "local_stop.h"
#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/tag_value.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

const CompiledOutput& output_of(const CompiledConfig& config,
                                const OutputAt& place) noexcept {
    return config.channels[place.channel]
        .devices[place.device]
        .outputs[place.output];
}

// The level of a line's raw value, as the records of 8.13.1 name it.
std::optional<TagValue> level_of(const std::optional<RawValue>& written) {
    if (!written.has_value()) {
        return std::nullopt;
    }
    return bool_value((written->pattern & 1U) != 0);
}

}  // namespace

KeptLines::~KeptLines() {
    end();
}

void KeptLines::reserve(std::size_t channels, std::size_t outputs) {
    channels_.reserve(channels);
    outputs_.reserve(outputs);
}

void KeptLines::hold(std::size_t index,
                     std::unique_ptr<HalChannelState> state) noexcept {
    channels_.push_back(Held{.index = index, .state = std::move(state)});
}

void KeptLines::stays(const OutputAt& place,
                      const std::optional<RawValue>& written) noexcept {
    outputs_.push_back(
        Output{.place = place, .written = written, .gone = false});
}

void KeptLines::write(Output& output, const OrderChoice& choice,
                      FailSafeCondition condition) noexcept {
    const auto held =
        std::ranges::find(channels_, output.place.channel,
                          [](const Held& each) { return each.index; });
    if (held == channels_.end() || config_ == nullptr) {
        return;
    }
    const CompiledChannel& channel = config_->channels[output.place.channel];
    std::size_t first = 0;
    for (std::uint32_t device = 0; device < output.place.device; ++device) {
        first += channel.devices[device].points.size();
    }
    const CompiledDevice& device = channel.devices[output.place.device];
    const CompiledOutput& compiled = device.outputs[output.place.output];
    const std::array<HalWrite, 1> writes{HalWrite{
        .point = static_cast<std::uint32_t>(first + compiled.point),
        .value =
            fail_safe_raw(device.points[compiled.point], compiled, choice)}};
    std::array<HalWriteResult, 1> results{HalWriteResult::NOT_WRITTEN};
    const HalStatus status =
        hal_->set_safe_state(channel, *held->state, writes, results);
    const bool applied =
        status == HalStatus::OK && results.front() == HalWriteResult::OK;
    if (applied) {
        output.written = writes.front().value;
    } else if (status == HalStatus::OK &&
               results.front() == HalWriteResult::UNKNOWN) {
        output.written.reset();
    }
    if (log_ == nullptr) {
        return;
    }
    (void)log_->push(
        applied ? LogLevel::NOTICE : LogLevel::ERROR, clock_->realtime_ns(),
        applied ? "output's fail-safe write applied while its line was held "
                  "across a generation change"
                : "output's fail-safe write failed while its line was held "
                  "across a generation change",
        {{"MESSAGE_ID", "io-failsafe"},
         {"OUTPUT", compiled.name},
         {"EVENT", event_word(FailSafeEvent::STATE)},
         {"CONDITION", condition_word(condition)},
         {"FROM", state_word(FailSafeState::PENDING)},
         {"TO", state_word(applied ? FailSafeState::APPLIED
                                   : FailSafeState::FAILED)}});
}

void KeptLines::limit_passed() noexcept {
    if (limited_ || config_ == nullptr) {
        return;
    }
    limited_ = true;
    for (Output& output : outputs_) {
        const std::optional<OrderChoice>& safe =
            output_of(*config_, output.place).fail_safe.safe;
        if (safe.has_value()) {
            write(output, *safe, FailSafeCondition::GENERATION);
        }
    }
}

void KeptLines::hand_over(CompiledConfig& next) noexcept {
    if (config_ == nullptr) {
        return;
    }
    try {
        const std::vector<OutputAt> gone = gone_outputs(*config_, next);
        const std::vector<OutputAt> served = served_outputs(next);
        for (Output& output : outputs_) {
            output.gone = std::ranges::find(gone, output.place) != gone.end();
            if (output.gone) {
                continue;
            }
            const std::string_view name =
                output_of(*config_, output.place).name;
            const auto found =
                std::ranges::find(served, name, [&next](const OutputAt& place) {
                    return std::string_view(output_of(next, place).name);
                });
            if (found == served.end()) {
                output.gone = true;
                continue;
            }
            OutputFailSafe& keys = next.channels[found->channel]
                                       .devices[found->device]
                                       .outputs[found->output]
                                       .fail_safe;
            keys.at_start =
                output.written.has_value() ? AtStart::LEVEL : AtStart::HOLD;
            keys.start_level = output.written.value_or(RawValue{});
        }
    } catch (const std::bad_alloc&) {
        // Not known which stay: each takes its end, the safe side (Q5).
        for (Output& output : outputs_) {
            output.gone = true;
        }
    }
}

void KeptLines::end_output(Output& output) noexcept {
    const CompiledOutput& compiled = output_of(*config_, output.place);
    const OutputFailSafe& keys = compiled.fail_safe;
    if (keys.on_shutdown == FailSafeAction::SAFE && keys.safe.has_value()) {
        write(output, *keys.safe, FailSafeCondition::SHUTDOWN);
    } else if (keys.on_shutdown == FailSafeAction::RELEASE &&
               keys.release.has_value()) {
        write(output, *keys.release, FailSafeCondition::SHUTDOWN);
    } else {
        log_uncontrolled(log_.get(), *clock_, compiled.name,
                         level_of(output.written));
    }
}

void KeptLines::close() noexcept {
    if (config_ != nullptr) {
        for (Output& output : outputs_) {
            if (output.gone) {
                end_output(output);
            }
        }
    }
    release();
}

void KeptLines::end() noexcept {
    if (config_ != nullptr) {
        for (Output& output : outputs_) {
            end_output(output);
        }
    }
    release();
}

void KeptLines::release() noexcept {
    if (config_ != nullptr) {
        for (Held& held : channels_) {
            hal_->close_channel(config_->channels[held.index], *held.state);
        }
    }
    channels_.clear();
    outputs_.clear();
    config_.reset();
}

}  // namespace scada::driver::detail
