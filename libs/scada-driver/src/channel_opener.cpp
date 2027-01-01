#include "channel_opener.h"

#include "channel_end.h"

#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/reload.h"
#include "scada/driver/transport.h"

#include "helper_mailbox.h"
#include "log_limit.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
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
        case OpenStatus::GONE:
            return "gone";
        case OpenStatus::MOVING:
            return "moving";
        case OpenStatus::REFUSED:
            return "refused";
        case OpenStatus::NOT_TRIED:
            break;
    }
    return "not_tried";
}

}  // namespace

ChannelOpener::ChannelOpener(const Hal& hal,
                             std::span<const CompiledChannel> channels,
                             const Clock& clock)
    : hal_(&hal),
      channels_(channels),
      clock_(&clock),
      limit_(2, channels.size()) {
    slots_.reserve(channels.size());
    mailboxes_.reserve(channels.size());
    entries_.resize(channels.size());
    for (std::size_t index = 0; index < channels.size(); ++index) {
        // A write per point at most (one per line in a call, 13.5), and a
        // sample per point (D-359).
        std::size_t points = 0;
        for (const CompiledDevice& device : channels[index].devices) {
            points += device.points.size();
        }
        slots_.push_back(std::make_unique<ChannelSlot>(points));
        mailboxes_.push_back(std::make_unique<HelperMailbox>(points, points));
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
        if (entries_[index].state != nullptr &&
            slots_[index]->status() == OpenStatus::GONE) {
            take_back(index, now);
        }
    }
    for (std::size_t index = 0; index < channels_.size(); ++index) {
        const Entry& entry = entries_[index];
        // A disabled channel, one this build cannot run included (11.3), is
        // never connected (3.5, 12; #517).
        if (!open || entry.state != nullptr || !channels_[index].enabled) {
            continue;
        }
        if (now >= entry.next_try_ns && try_open(index, now)) {
            continue;
        }
        next = std::min(next, entry.next_try_ns);
    }
    log_due(now);
    return next;
}

namespace {

// Whether an open of `channel` at START would request an output at LEVEL,
// the level this process wrote last (D-355).
bool opens_at_level(const CompiledChannel& channel) noexcept {
    return std::ranges::any_of(
        channel.devices, [](const CompiledDevice& device) {
            return std::ranges::any_of(
                device.outputs, [](const CompiledOutput& output) {
                    return output.fail_safe.at_start == AtStart::LEVEL;
                });
        });
}

}  // namespace

bool ChannelOpener::try_open(std::size_t index, std::int64_t now) noexcept {
    Entry& entry = entries_[index];
    const CompiledChannel& channel = channels_[index];
    std::unique_ptr<HalChannelState> state;
    // After a GONE, every try is a reopen until one succeeds: the device
    // that came back may be a new or a reset one (13.5; D-351). So after an
    // open at LEVEL that failed: the device may have gone and come back,
    // and must not be given the level written last.
    const bool reopen = entry.gone || entry.reopen_due;
    const HalStatus status = hal_->open_channel(
        channel, reopen ? OpenKind::REOPEN : OpenKind::START, state);
    bool placed = false;
    if (status == HalStatus::OK && state != nullptr) {
        placed =
            place(index, *state, reopen ? TakeOver::REOPEN : TakeOver::START);
        if (!placed) {
            // Refused by its placement (D-359): the lines are released, and
            // the open counts as FAILED below, retried at the back-off.
            hal_->close_channel(channel, *state);
            state.reset();
        }
    }
    if (placed) {
        entry.state = std::move(state);
        // Only a later GONE makes the next try a reopen again. No test sees
        // this clear: the opener lives one generation, and none of them
        // fails an open after a success on the same channel without a
        // GONE, which reopens anyway. Kept so that a stale flag can never
        // make a START a REOPEN (D-351).
        entry.reopen_due = false;
        if (entry.gone) {
            // The device is back (13.5): one limited record.
            entry.gone = false;
            const OpenStatus was = entry.logged;
            entry.logged = OpenStatus::OPEN;
            note_limited(RETURNED, index, now, was);
        } else {
            note(index, OpenStatus::OPEN);
        }
        return true;
    }
    if (state != nullptr) {
        // A backend that set a state with FAILED or ABSENT broke 13.5's
        // strong guarantee: its lines are released all the same, so that
        // no line descriptor leaks (the systems review of PR 360).
        hal_->close_channel(channel, *state);
        state.reset();
    }
    if (opens_at_level(channel)) {
        entry.reopen_due = true;
    }
    const std::int64_t max_ns =
        std::max<std::int64_t>(channel.connection.reconnect_max_ns, 1);
    if (status == HalStatus::ABSENT) {
        // At the maximum back-off, so that a device plugged back in is
        // found again without a restart (13.5).
        entry.next_try_ns = now + max_ns;
        slots_[index]->failed(OpenStatus::ABSENT);
        if (!entry.gone || entry.logged != OpenStatus::GONE) {
            // A device gone and still away is no change (13.5).
            note(index, OpenStatus::ABSENT);
        }
        return false;
    }
    if (status == HalStatus::REFUSED) {
        // No retry can help until the configuration or the unit changes
        // (13.5; #675): at the maximum back-off, as ABSENT, so that a fixed
        // unit is found without a restart; logged once while it stays.
        entry.next_try_ns = now + max_ns;
        slots_[index]->failed(OpenStatus::REFUSED);
        note(index, OpenStatus::REFUSED);
        return false;
    }
    // FAILED, or an OK that set no state (a backend bug, taken as a
    // failure): the channel's back-off, doubling to its maximum.
    entry.next_try_ns = now + entry.backoff_ns;
    entry.backoff_ns = std::min(max_ns, entry.backoff_ns * 2);
    slots_[index]->failed(OpenStatus::FAILED);
    note(index, OpenStatus::FAILED);
    return false;
}

void ChannelOpener::seed(const OutputAt& place,
                         const OutputSeed& seed) noexcept {
    if (place.channel >= channels_.size()) {
        return;
    }
    const CompiledChannel& channel = channels_[place.channel];
    if (place.device >= channel.devices.size() ||
        place.output >= channel.devices[place.device].outputs.size()) {
        return;
    }
    std::size_t point =
        channel.devices[place.device].outputs[place.output].point;
    for (std::uint32_t device = 0; device < place.device; ++device) {
        point += channel.devices[device].points.size();
    }
    slots_[place.channel]->seed(point, seed);
}

LineLevel ChannelOpener::found_level(std::size_t index,
                                     std::size_t output) const noexcept {
    if (index >= channels_.size()) {
        return LineLevel::NOT_KNOWN;
    }
    std::size_t first = 0;
    for (const CompiledDevice& device : channels_[index].devices) {
        if (output < device.outputs.size()) {
            return slots_[index]->found(first + device.outputs[output].point);
        }
        output -= device.outputs.size();
        first += device.points.size();
    }
    return LineLevel::NOT_KNOWN;
}

std::unique_ptr<HalChannelState> ChannelOpener::adopt_handed(
    std::size_t index, std::unique_ptr<HalChannelState> state) noexcept {
    if (index >= entries_.size() || state == nullptr) {
        return state;
    }
    Entry& entry = entries_[index];
    if (place(index, *state, TakeOver::HANDED)) {
        entry.state = std::move(state);
        // Nothing was opened on the hardware: a consumer that counts real
        // opens leaves WAS `handed` out (DI 11.3; SCADA's ruling on d2d-2).
        note(index, OpenStatus::OPEN, "handed");
        return nullptr;
    }
    // Refused by its placement (D-359): its lines are released, and the
    // open that follows is a reopen's, as after the fallback (D-404).
    hal_->close_channel(channels_[index], *state);
    entry.reopen_due = true;
    return nullptr;
}

void ChannelOpener::note_limited(std::size_t type, std::size_t channel,
                                 std::int64_t now, OpenStatus was) noexcept {
    if (limit_.admit(type, channel, now, 1) &&
        !log_limited(type, channel, 1, was)) {
        limit_.give_back(type, channel, 1);
    }
}

void ChannelOpener::take_back(std::size_t index, std::int64_t now) noexcept {
    Entry& entry = entries_[index];
    const CompiledChannel& channel = channels_[index];
    // The scan thread stored GONE after its last use of the state, which
    // the status load above read with acquire: the state is this thread's.
    // No set_safe_state: a gone device cannot be written. The scan
    // journalled each applied fail-safe row's level as not known, and
    // sends it again once the channel is open again (D-351).
    hal_->close_channel(channel, *entry.state);
    entry.state.reset();
    slots_[index]->reclaim();
    // Opened again as ABSENT, at the maximum back-off (13.5); a later
    // FAILED starts its back-off from the minimum again.
    const std::int64_t max_ns =
        std::max<std::int64_t>(channel.connection.reconnect_max_ns, 1);
    entry.next_try_ns = now + max_ns;
    entry.backoff_ns =
        std::max<std::int64_t>(channel.connection.reconnect_min_ns, 1);
    slots_[index]->failed(OpenStatus::ABSENT);
    entry.gone = true;
    const OpenStatus was = entry.logged;
    entry.logged = OpenStatus::GONE;
    note_limited(WENT, index, now, was);
}

void ChannelOpener::log_due(std::int64_t now) noexcept {
    LogSummary summary{};
    while (limit_.next_due(now, summary)) {
        if (!log_limited(summary.kind, summary.key, summary.count,
                         std::nullopt)) {
            limit_.give_back(summary.kind, summary.key, summary.count);
            return;  // the queue is full: the rest at a later poll
        }
    }
}

bool ChannelOpener::log_limited(std::size_t kind, std::size_t index,
                                std::uint64_t episodes,
                                std::optional<OpenStatus> was) noexcept {
    if (log_ == nullptr || index >= channels_.size()) {
        return true;  // nowhere to log it: dropped, as any record is
    }
    const bool went = kind == WENT;
    try {
        const std::string count = std::to_string(episodes);
        const std::string_view message =
            went ? "local channel's device is gone: its points are BAD "
                   "ABSENT and it is opened again when the device returns"
                 : "local channel's device is back: the channel is open "
                   "again";
        const std::string_view state =
            status_name(went ? OpenStatus::GONE : OpenStatus::OPEN);
        const LogLevel level = went ? LogLevel::WARNING : LogLevel::NOTICE;
        if (!was.has_value()) {
            // A summary of the events the limit held: no single WAS.
            return log_->push(level, clock_->realtime_ns(), message,
                              {{"MESSAGE_ID", "io-channel-open"},
                               {"CHANNEL", channels_[index].name},
                               {"STATE", state},
                               {"EPISODES", count}});
        }
        return log_->push(level, clock_->realtime_ns(), message,
                          {{"MESSAGE_ID", "io-channel-open"},
                           {"CHANNEL", channels_[index].name},
                           {"STATE", state},
                           {"WAS", status_name(*was)},
                           {"EPISODES", count}});
    } catch (const std::bad_alloc&) {
        return false;
    }
}

std::size_t ChannelOpener::close_all() noexcept {
    std::size_t unadopted = 0;
    for (std::size_t index = 0; index < channels_.size(); ++index) {
        Entry& entry = entries_[index];
        if (entry.state == nullptr) {
            continue;
        }
        if (slots_[index]->abandoned()) {
            // Its helper may still be in a call with it (D-359): never
            // closed, never freed, before the process ends without
            // destructors.
            [[maybe_unused]] const HalChannelState* left =
                entry.state.release();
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

namespace {

// WHY of `io-channel-placement` (11.3; 0.38).
std::string_view reason_name(PlacementReason reason) noexcept {
    switch (reason) {
        case PlacementReason::SCAN_EXPLICIT:
            return "scan_explicit";
        case PlacementReason::HELPER_EXPLICIT:
            return "helper_explicit";
        case PlacementReason::IIO:
            return "iio";
        case PlacementReason::AUTO_PLATFORM:
            return "auto_platform";
        case PlacementReason::AUTO_OFF_PLATFORM:
            return "auto_off_platform";
    }
    return "unknown";
}

// BUS of `io-channel-placement` (11.3; DI 0.68, D-407).
std::string_view bus_name(PlacementBus bus) noexcept {
    switch (bus) {
        case PlacementBus::NONE:
            return "none";
        case PlacementBus::PLATFORM:
            return "platform";
        case PlacementBus::I2C:
            return "i2c";
        case PlacementBus::SPI:
            return "spi";
        case PlacementBus::USB:
            return "usb";
        case PlacementBus::OTHER:
            return "other";
        case PlacementBus::UNKNOWN:
            break;
    }
    return "unknown";
}

}  // namespace

bool ChannelOpener::place(std::size_t index, HalChannelState& state,
                          TakeOver take_over) noexcept {
    HalPlacement placed = hal_->placement(channels_[index], state);
    if (entries_[index].moved) {
        // Moved by 13.1's slow-call rule: on a helper until the process
        // restarts, whatever the placement answers (D-410). The bound is
        // still the backend's, which the cap below checks.
        placed.helper = true;
    }
    if (placed.call_bound_ns <= 0 || placed.call_bound_ns > MAX_CALL_BOUND_NS) {
        // 13.1: a call bound above the cap fails the open, so that the stop
        // budget stays fixed (D-359).
        log_placement(index, placed,
                      "the call bound is not within 1 ns to the cap of 5 s");
        return false;
    }
    if (placed.helper) {
        if (helpers_ == nullptr || !helpers_->give_to_helper(index, state)) {
            log_placement(index, placed, "no helper thread could be had");
            return false;
        }
    }
    hal_->found_levels(channels_[index], state, slots_[index]->found_to_set());
    if (take_over == TakeOver::HANDED) {
        slots_[index]->forget_found_of_seeded();
    }
    // 13.1's rule may move a channel not placed on the scan thread
    // explicitly; never one that serves an output (D-410, D-411).
    const bool may_move = !entries_[index].moved &&
                          placed.reason != PlacementReason::SCAN_EXPLICIT;
    const bool outputs = serves_outputs(channels_[index]);
    slots_[index]->hand_over(&state, placed.helper, placed.call_bound_ns,
                             take_over, may_move && !outputs,
                             may_move && outputs);
    log_placement(index, placed, {});
    if (outputs && !placed.helper) {
        warn_bus_may_stall(index, placed);
    }
    return true;
}

void ChannelOpener::warn_bus_may_stall(std::size_t index,
                                       const HalPlacement& placed) noexcept {
    Entry& entry = entries_[index];
    if (placed.bus == PlacementBus::NONE ||
        placed.bus == PlacementBus::PLATFORM || entry.bus_warned) {
        return;
    }
    entry.bus_warned = true;  // not again at each reopen
    if (log_ == nullptr) {
        return;
    }
    (void)log_->push(
        LogLevel::WARNING, clock_->realtime_ns(),
        "a channel with outputs is called on the scan thread, and its chip "
        "is not memory-mapped: a hung bus stalls the scan, the process then "
        "exits and every local output goes to its on_shutdown",
        {{"MESSAGE_ID", "io-outputs-bus-may-stall"},
         {"CHANNEL", channels_[index].name},
         {"BUS", bus_name(placed.bus)}});
}

void ChannelOpener::log_placement(std::size_t index, const HalPlacement& placed,
                                  std::string_view failure) noexcept {
    if (log_ == nullptr) {
        return;
    }
    // A 64-bit count of ns fits 20 digits, with its sign.
    constexpr std::size_t BOUND_DIGITS = 21;
    std::array<char, BOUND_DIGITS> bound{};
    const auto made = std::to_chars(bound.data(), bound.data() + bound.size(),
                                    placed.call_bound_ns);
    const std::string_view bound_ns(
        bound.data(), static_cast<std::size_t>(made.ptr - bound.data()));
    const std::string_view where = placed.helper ? "helper" : "scan";
    if (!failure.empty()) {
        (void)log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                         "local channel not opened: its placement was refused",
                         {{"MESSAGE_ID", "io-channel-placement"},
                          {"CHANNEL", channels_[index].name},
                          {"PLACEMENT", where},
                          {"WHY", why(index, placed)},
                          {"BUS", bus_name(placed.bus)},
                          {"CALL_BOUND_NS", bound_ns},
                          {"REASON", failure}});
        return;
    }
    (void)log_->push(LogLevel::INFO, clock_->realtime_ns(),
                     placed.helper ? "local channel runs on a helper thread"
                                   : "local channel runs on the scan thread",
                     {{"MESSAGE_ID", "io-channel-placement"},
                      {"CHANNEL", channels_[index].name},
                      {"PLACEMENT", where},
                      {"WHY", why(index, placed)},
                      {"BUS", bus_name(placed.bus)},
                      {"CALL_BOUND_NS", bound_ns}});
}

std::string_view ChannelOpener::why(std::size_t index,
                                    const HalPlacement& placed) const noexcept {
    return entries_[index].moved ? "moved" : reason_name(placed.reason);
}

void ChannelOpener::note(std::size_t index, OpenStatus status,
                         std::string_view was_given) noexcept {
    Entry& entry = entries_[index];
    if (entry.logged == status) {
        return;  // once per change, not at every retry (13.5)
    }
    const OpenStatus was = entry.logged;
    entry.logged = status;
    if (log_ == nullptr) {
        return;
    }
    LogLevel level =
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
    } else if (status == OpenStatus::REFUSED) {
        // The remedy is in the record (#675): a retry finds the same.
        level = LogLevel::ERROR;
        message =
            "local channel refused by its configuration on this unit: its "
            "outputs are not driven and its tags are BAD; fix the "
            "configuration or the unit, then commit or restart scada-io";
    }
    (void)log_->push(
        level, clock_->realtime_ns(), message,
        {{"MESSAGE_ID", "io-channel-open"},
         {"CHANNEL", channels_[index].name},
         {"STATE", status_name(status)},
         {"WAS", was_given.empty() ? status_name(was) : was_given}});
}

}  // namespace scada::driver::detail
