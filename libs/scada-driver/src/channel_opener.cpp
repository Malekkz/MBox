#include "channel_opener.h"

#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace scada::driver::detail {

namespace {

[[nodiscard]] std::string_view status_name(OpenStatus status) noexcept {
    switch (status) {
        case OpenStatus::FAILED:
            return "failed";
        case OpenStatus::ABSENT:
            return "absent";
        case OpenStatus::OPEN:
            return "open";
        case OpenStatus::NOT_TRIED:
            break;
    }
    return "not_tried";
}

}  // namespace

ChannelOpener::ChannelOpener(const Hal& hal,
                             std::span<const CompiledChannel> channels,
                             const Clock& clock)
    : hal_(&hal), channels_(channels), clock_(&clock) {
    slots_.reserve(channels.size());
    entries_.resize(channels.size());
    for (std::size_t index = 0; index < channels.size(); ++index) {
        slots_.push_back(std::make_unique<ChannelSlot>());
        entries_[index].backoff_ns = std::max<std::int64_t>(
            channels[index].connection.reconnect_min_ns, 1);
    }
}

ChannelOpener::~ChannelOpener() {
    (void)close_all();
}

std::int64_t ChannelOpener::poll(std::int64_t now, bool open) noexcept {
    std::int64_t next = NEVER_NS;
    if (stopped_) {
        return next;
    }
    for (std::size_t index = 0; index < channels_.size(); ++index) {
        Entry& entry = entries_[index];
        // A disabled channel, one this build cannot run included (11.3), is
        // never connected (3.5, 12; #517).
        if (!open || entry.state != nullptr || !channels_[index].enabled) {
            continue;
        }
        if (now < entry.next_try_ns) {
            next = std::min(next, entry.next_try_ns);
            continue;
        }
        const CompiledChannel& channel = channels_[index];
        std::unique_ptr<HalChannelState> state;
        const HalStatus status = hal_->open_channel(channel, state);
        if (status == HalStatus::OK && state != nullptr) {
            entry.state = std::move(state);
            slots_[index]->hand_over(entry.state.get());
            note(index, OpenStatus::OPEN);
            continue;
        }
        if (state != nullptr) {
            // A backend that set a state with FAILED or ABSENT broke 13.5's
            // strong guarantee: its lines are released all the same, so
            // that no line descriptor leaks (the systems review of PR 360).
            hal_->close_channel(channel, *state);
            state.reset();
        }
        const std::int64_t max_ns =
            std::max<std::int64_t>(channel.connection.reconnect_max_ns, 1);
        if (status == HalStatus::ABSENT) {
            // At the maximum back-off, so that a device plugged back in is
            // found again without a restart (13.5).
            entry.next_try_ns = now + max_ns;
            slots_[index]->failed(OpenStatus::ABSENT);
            note(index, OpenStatus::ABSENT);
        } else {
            // FAILED, or an OK that set no state (a backend bug, taken as
            // a failure): the channel's back-off, doubling to its maximum.
            entry.next_try_ns = now + entry.backoff_ns;
            entry.backoff_ns = std::min(max_ns, entry.backoff_ns * 2);
            slots_[index]->failed(OpenStatus::FAILED);
            note(index, OpenStatus::FAILED);
        }
        next = std::min(next, entry.next_try_ns);
    }
    return next;
}

std::size_t ChannelOpener::close_all() noexcept {
    std::size_t unadopted = 0;
    for (std::size_t index = 0; index < channels_.size(); ++index) {
        Entry& entry = entries_[index];
        if (entry.state == nullptr) {
            continue;
        }
        if (!slots_[index]->adopted()) {
            ++unadopted;
        }
        hal_->close_channel(channels_[index], *entry.state);
        entry.state.reset();
    }
    return unadopted;
}

void ChannelOpener::note(std::size_t index, OpenStatus status) noexcept {
    Entry& entry = entries_[index];
    if (entry.logged == status) {
        return;  // once per change, not at every retry (13.5)
    }
    const OpenStatus was = entry.logged;
    entry.logged = status;
    if (log_ == nullptr) {
        return;
    }
    const LogLevel level =
        status == OpenStatus::OPEN ? LogLevel::INFO : LogLevel::WARNING;
    std::string_view message = "local channel opened";
    if (status == OpenStatus::FAILED) {
        message =
            "local channel could not be opened: its outputs are not "
            "driven and its tags are BAD";
    } else if (status == OpenStatus::ABSENT) {
        message =
            "local channel's device is absent: its outputs are not "
            "driven and its tags are BAD";
    }
    (void)log_->push(level, clock_->realtime_ns(), message,
                     {{"MESSAGE_ID", "io-channel-open"},
                      {"CHANNEL", channels_[index].name},
                      {"STATE", status_name(status)},
                      {"WAS", status_name(was)}});
}

}  // namespace scada::driver::detail
