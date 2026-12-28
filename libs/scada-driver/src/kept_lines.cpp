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
#include <span>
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

void KeptLines::plan(const CompiledConfig& config,
                     std::span<const OutputAt> staying) {
    channels_.reserve(config.channels.size());
    outputs_.reserve(staying.size());
    for (const OutputAt& place : staying) {
        outputs_.push_back(
            Output{.place = place, .written = std::nullopt, .gone = false});
    }
    config_ = &config;
}

bool KeptLines::plans(std::size_t index) const noexcept {
    return std::ranges::any_of(outputs_, [index](const Output& output) {
        return output.place.channel == index;
    });
}

void KeptLines::hold(std::size_t index, std::unique_ptr<HalChannelState> state,
                     bool gone) noexcept {
    // Within the capacity `plan` took: one per channel planned.
    channels_.push_back(
        Held{.index = index, .state = std::move(state), .gone = gone});
}

void KeptLines::drop_not_held() noexcept {
    std::erase_if(outputs_, [this](const Output& output) {
        return std::ranges::none_of(channels_, [&output](const Held& each) {
            return each.index == output.place.channel;
        });
    });
}

void KeptLines::write(Output& output, const OrderChoice& choice,
                      FailSafeCondition condition) noexcept {
    const auto held =
        std::ranges::find(channels_, output.place.channel,
                          [](const Held& each) { return each.index; });
    if (held == channels_.end() || held->gone || config_ == nullptr) {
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
    if (status == HalStatus::GONE) {
        // Its device went away: no call follows but the close (13.5), and
        // no level of its lines is known any more (D-351).
        held->gone = true;
        for (Output& each : outputs_) {
            if (each.place.channel == held->index) {
                each.written.reset();
            }
        }
    } else if (applied) {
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
    limit(true);
}

void KeptLines::limit_passed_before() noexcept {
    limit(false);
}

void KeptLines::limit(bool all) noexcept {
    if (limited_ || config_ == nullptr) {
        return;
    }
    limited_ = true;
    for (Output& output : outputs_) {
        const CompiledDevice& device = config_->channels[output.place.channel]
                                           .devices[output.place.device];
        const CompiledOutput& compiled = device.outputs[output.place.output];
        const std::optional<OrderChoice>& safe = compiled.fail_safe.safe;
        if (!safe.has_value()) {
            continue;
        }
        const RawValue value =
            fail_safe_raw(device.points[compiled.point], compiled, *safe);
        if (all || !output.written.has_value() ||
            output.written->pattern != value.pattern) {
            write(output, *safe, FailSafeCondition::GENERATION);
        }
    }
}

bool KeptLines::gone_while_held(std::size_t channel) const noexcept {
    return std::ranges::any_of(channels_, [channel](const Held& held) {
        return held.index == channel && held.gone;
    });
}

void KeptLines::hand_over(CompiledConfig& next) noexcept {
    if (config_ == nullptr) {
        return;
    }
    try {
        reopens_.clear();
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
            if (gone_while_held(output.place.channel)) {
                // Its device went away while held: the open that follows is
                // a reopen's (D-351): the safe value where it has one, else
                // as found, never the level written last, which the device
                // that came back would replay.
                keys.at_start =
                    keys.safe.has_value() ? AtStart::SAFE : AtStart::HOLD;
                keys.start_level = RawValue{};
                if (std::ranges::find(reopens_, found->channel) ==
                    reopens_.end()) {
                    reopens_.push_back(found->channel);
                }
                continue;
            }
            keys.at_start =
                output.written.has_value() ? AtStart::LEVEL : AtStart::HOLD;
            keys.start_level = output.written.value_or(RawValue{});
        }
    } catch (const std::bad_alloc&) {
        // Not known which stay: each takes its end, the safe side (Q5); no
        // output stays, so no channel needs to be marked a reopen.
        reopens_.clear();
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
    // A plan never carried out has no line of its own to end.
    drop_not_held();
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
            if (held.state != nullptr) {  // null: given back, the opener's
                hal_->close_channel(config_->channels[held.index],
                                    *held.state);
            }
        }
    }
    channels_.clear();
    outputs_.clear();
    config_ = nullptr;
    owned_.reset();
}

}  // namespace scada::driver::detail
