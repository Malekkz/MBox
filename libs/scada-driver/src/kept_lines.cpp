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
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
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
    // `hand_over` and `reconfigure` take no memory: one of each per
    // channel held at most.
    reopens_.reserve(config.channels.size());
    handed_.reserve(config.channels.size());
    seeds_.reserve(staying.size());
    outputs_.reserve(staying.size());
    for (const OutputAt& place : staying) {
        outputs_.push_back(Output{.place = place,
                                  .written = std::nullopt,
                                  .gone = false,
                                  .seed = std::nullopt,
                                  .touched = false});
    }
    config_ = &config;
}

bool KeptLines::plans(std::size_t index) const noexcept {
    // A channel the next configuration takes over is held whether or not an
    // output of it stays (D-404): its inputs keep their debounce, and its
    // new or REPLACE outputs are requested by the hand-over, journalled.
    return std::ranges::any_of(outputs_,
                               [index](const Output& output) {
                                   return output.place.channel == index;
                               }) ||
           std::ranges::any_of(handovers_, [index](const LineHandOver& each) {
               return each.old_channel == index;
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
    output.touched = true;
    const HalStatus status =
        hal_->set_safe_state(channel, *held->state, writes, results);
    // By the line's own result, of a FAILED call too (13.5; D-411).
    const bool applied =
        status != HalStatus::GONE && results.front() == HalWriteResult::OK;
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
    } else if (results.front() == HalWriteResult::UNKNOWN) {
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
    // `next` is not changed any more: a channel handed over is not opened,
    // so no `at_start` of LEVEL is set (D-404 supersedes D-355's gap).
    (void)next;
    reopens_.clear();
    if (config_ == nullptr) {
        return;
    }
    for (Held& held : channels_) {
        const auto found = std::ranges::find(handovers_, held.index,
                                             &LineHandOver::old_channel);
        if (found == handovers_.end()) {
            // No channel of `next` takes its lines (the driver ended its
            // outputs already, as gone): any left end at the close.
            for (Output& output : outputs_) {
                output.gone = output.gone || output.place.channel == held.index;
            }
            continue;
        }
        if (held.gone) {
            // Its device went away while held: not handed, but closed and
            // opened as a reopen (D-351): the safe value where an output has
            // one, else as found, never the level written last.
            reopens_.push_back(found->new_channel);
            continue;
        }
        held.handover = &*found;
    }
}

void KeptLines::reconfigure(const CompiledConfig& next,
                            std::uint64_t& failures) noexcept {
    if (config_ == nullptr) {
        return;
    }
    // Every release before the first request, over all the channels (13.5;
    // D-404): a line that moves between two of them is then free when its
    // new channel requests it. A channel closed here frees its lines too.
    // One with no state was given back before it was held (D-406): the old
    // generation's opener has closed it already, before this one began
    // (`Driver::Impl::release`), so it holds no line and gets no call; its
    // reopen is noted by `hand_over`.
    for (Held& held : channels_) {
        if (held.state != nullptr) {
            release_channel(held, next, failures);
        }
    }
    for (Held& held : channels_) {
        if (held.state == nullptr) {
            continue;  // closed above, or before it was held
        }
        const LineHandOver& handover = *held.handover;
        const CompiledChannel& old = config_->channels[held.index];
        const CompiledChannel& channel = next.channels[handover.new_channel];
        if (hal_->reconfigure_channel(old, channel, handover.changes,
                                      *held.state) != HalStatus::OK) {
            fall_back(held, channel.name, "reconfigure_channel answered FAILED",
                      failures);
            continue;
        }
        log_reconfigured(channel, handover.changes);
        seed_outputs(held, next);
        handed_.push_back(Handed{.index = handover.new_channel,
                                 .state = std::move(held.state)});
    }
    // Their outputs are not ended at the close: handed, ended above, or of
    // a state closed whose lines are not known (13.4's rules of a crash).
    std::erase_if(channels_,
                  [](const Held& held) { return held.state == nullptr; });
    drop_not_held();
}

void KeptLines::release_channel(Held& held, const CompiledConfig& next,
                                std::uint64_t& failures) noexcept {
    const CompiledChannel& old = config_->channels[held.index];
    if (held.handover == nullptr) {
        // No channel of `next` takes it over, or its device went away while
        // it was held or just before (`hand_over`; D-406): ended and closed,
        // as `close` would. A gone one gets no call but the close.
        end_gone(held.index);
        close_held(held);
        return;
    }
    const LineHandOver& handover = *held.handover;
    const CompiledChannel& channel = next.channels[handover.new_channel];
    if (!hal_->reconfigures(old, channel)) {
        // Expected, not a defect: a backend that does not reconfigure yet
        // (`iio`; the C++ review of PR 663), or a channel that keeps its
        // name and changes its backend. Closed once and opened as a REOPEN; not
        // counted.
        close_held(held);
        reopens_.push_back(handover.new_channel);
        log_reopened(channel.name);
        return;
    }
    const HalStatus released =
        hal_->release_lines(old, channel, handover.changes, *held.state);
    if (released == HalStatus::REFUSED) {
        // `next` asks of this unit what its backend cannot serve (13.5;
        // #675): no line was released, and it is no defect, so no fallback
        // is counted. Closed and opened again, which answers REFUSED and is
        // logged once there.
        close_held(held);
        reopens_.push_back(handover.new_channel);
        return;
    }
    if (released != HalStatus::OK) {
        fall_back(held, channel.name, "release_lines answered FAILED",
                  failures);
    }
}

void KeptLines::fall_back(Held& held, std::string_view channel,
                          std::string_view reason,
                          std::uint64_t& failures) noexcept {
    // The fallback (D-404): the state is good only for its close, once, and
    // the levels of its output lines are not known; the open that follows
    // is a reopen's. A defect of the backend or the unit.
    close_held(held);
    reopens_.push_back(held.handover->new_channel);
    ++failures;
    log_handover_failed(channel, reason, failures);
}

void KeptLines::close_held(Held& held) noexcept {
    hal_->close_channel(config_->channels[held.index], *held.state);
    held.state.reset();
}

void KeptLines::end_gone(std::size_t channel) noexcept {
    for (Output& output : outputs_) {
        if (output.gone && output.place.channel == channel) {
            end_output(output);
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
    for (const Held& held : channels_) {
        end_gone(held.index);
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

void KeptLines::seed_outputs(const Held& held,
                             const CompiledConfig& next) noexcept {
    const LineHandOver& handover = *held.handover;
    const CompiledChannel& channel = next.channels[handover.new_channel];
    std::size_t first = 0;
    for (std::uint32_t device = 0; device < channel.devices.size(); ++device) {
        const CompiledDevice& each = channel.devices[device];
        for (std::uint32_t output = 0; output < each.outputs.size(); ++output) {
            const std::size_t point = first + each.outputs[output].point;
            if (!each.enabled || point >= handover.changes.size()) {
                continue;
            }
            const LineChange& change = handover.changes[point];
            if (change.kind == LineChangeKind::REPLACE ||
                change.old_point == LineChange::NO_POINT) {
                continue;  // a new output: its `at_start`, as at a START
            }
            const auto kept = std::ranges::find_if(
                outputs_, [this, &held, &change](const Output& each_kept) {
                    return each_kept.place.channel == held.index &&
                           each_kept.seed.has_value() &&
                           flat_point(each_kept.place) == change.old_point;
                });
            if (kept == outputs_.end()) {
                continue;
            }
            const std::optional<OutputSeed>& taken = kept->seed;
            if (!taken.has_value()) {
                continue;
            }
            OutputSeed seed = *taken;
            if (kept->touched) {
                seed.written = kept->written;
                seed.shown = kept->written.has_value()
                                 ? OutputSeed::Shown::SAFE
                                 : OutputSeed::Shown::NOT_KNOWN;
            }
            seeds_.push_back(
                SeedAt{.place = OutputAt{.channel = static_cast<std::uint32_t>(
                                             handover.new_channel),
                                         .device = device,
                                         .output = output},
                       .seed = seed});
        }
        first += each.points.size();
    }
}

std::uint32_t KeptLines::flat_point(const OutputAt& place) const noexcept {
    const CompiledChannel& channel = config_->channels[place.channel];
    std::size_t first = 0;
    for (std::uint32_t device = 0; device < place.device; ++device) {
        first += channel.devices[device].points.size();
    }
    return static_cast<std::uint32_t>(
        first + channel.devices[place.device].outputs[place.output].point);
}

void KeptLines::log_reconfigured(
    const CompiledChannel& channel,
    std::span<const LineChange> changes) const noexcept {
    if (log_ == nullptr) {
        return;
    }
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            const std::size_t point = first + output.point;
            if (device.enabled && point < changes.size() &&
                changes[point].kind == LineChangeKind::RECONFIGURE) {
                (void)log_->push(LogLevel::INFO, clock_->realtime_ns(),
                                 "the hand-over reconfigured the output's "
                                 "line in place, at the level it held",
                                 {{"MESSAGE_ID", "io-output-reconfigured"},
                                  {"CHANNEL", channel.name},
                                  {"OUTPUT", output.name}});
            }
        }
        first += device.points.size();
    }
}

void KeptLines::log_reopened(std::string_view channel) const noexcept {
    if (log_ == nullptr) {
        return;
    }
    (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                     "the channel is opened again as a reopen: its backend "
                     "does not yet reconfigure its lines (107-g3)",
                     {{"MESSAGE_ID", "io-channel-reopened"},
                      {"CHANNEL", channel},
                      {"REASON", "the backend does not reconfigure"}});
}

void KeptLines::log_handover_failed(std::string_view channel,
                                    std::string_view reason,
                                    std::uint64_t count) const noexcept {
    if (log_ == nullptr) {
        return;
    }
    // A 64-bit count fits 20 digits.
    constexpr std::size_t COUNT_DIGITS = 20;
    std::array<char, COUNT_DIGITS> digits{};
    const auto made =
        std::to_chars(digits.data(), digits.data() + digits.size(), count);
    (void)log_->push(
        LogLevel::WARNING, clock_->realtime_ns(),
        "the channel's lines could not be handed over: closed and opened "
        "again as a reopen (a defect of the backend or the unit)",
        {{"MESSAGE_ID", "io-channel-handover-failed"},
         {"CHANNEL", channel},
         {"REASON", reason},
         {"COUNT", std::string_view(digits.data(), made.ptr)}});
}

void KeptLines::release() noexcept {
    if (config_ != nullptr) {
        for (Held& held : channels_) {
            // Null: given back (the opener's) or handed over (the next
            // generation's).
            if (held.state != nullptr) {
                hal_->close_channel(config_->channels[held.index], *held.state);
            }
        }
    }
    channels_.clear();
    outputs_.clear();
    config_ = nullptr;
    owned_.reset();
}

}  // namespace scada::driver::detail
