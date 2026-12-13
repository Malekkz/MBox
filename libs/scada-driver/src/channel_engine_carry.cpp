// The engine's side of a reload (DI 3.2, 12; decision D-216): the run-time
// objects of the old engine, taken by name.

#include "scada/driver/carry_types.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/plan.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver {
namespace {

constexpr auto NOT_INIT =
    static_cast<std::uint16_t>(tag::QualityFlag::NOT_INIT);

// The point of the new device whose old index is `old_point`, or
// NOT_CARRIED.
std::uint32_t point_to(const DeviceCarry& carry,
                       std::uint32_t old_point) noexcept {
    const auto found =
        std::find(carry.point_from.begin(), carry.point_from.end(), old_point);
    return found == carry.point_from.end()
               ? NOT_CARRIED
               : static_cast<std::uint32_t>(found - carry.point_from.begin());
}

}  // namespace

bool ChannelEngine::take_over(ChannelEngine& old,
                              const ChannelCarry& carry) noexcept {
    if (old.taken_ || old.order_in_progress() ||
        (carry.reconnect && transport_ == old.transport_)) {
        return false;
    }
    const std::int64_t now = clock_->monotonic_ns();
    // A reconnect row comes with the new endpoint's transport (refused
    // above otherwise), so another transport is what reconnects.
    const bool reconnect = transport_ != old.transport_;
    // The connection and its state (7.2, 7.3).
    channel_state_ = old.channel_state_;
    channel_events_ = old.channel_events_;
    counts_ = old.counts_;
    request_rate_ = old.request_rate_;
    backoff_ns_ = old.backoff_ns_;
    answered_since_connect_ = old.answered_since_connect_;
    own_close_ = old.own_close_;
    own_close_ns_ = old.own_close_ns_;
    next_connect_ns_ = old.next_connect_ns_;
    quiet_until_ns_ = old.quiet_until_ns_;
    discard_before_send_ = old.discard_before_send_;
    noisy_ = old.noisy_;
    jammed_ = old.jammed_;
    noisy_since_ns_ = old.noisy_since_ns_;
    connected_ = old.connected_ && !reconnect;
    const ChannelLink link = connected_ ? old.link_ : ChannelLink::DISCONNECTED;
    link_ = old.link_;  // what the sink shows; `set_link` writes a change
    if (connected_) {
        // An exchange left open stays open: a later generation change
        // does not keep this connection (D-226).
        exchange_open_ = old.exchange_open_;
        carry_ = std::min({old.carry_, rx_.size(), old.rx_.size()});
        std::copy_n(old.rx_.begin(), carry_, rx_.begin());
    }
    failures_.take_over(old.failures_, carry.devices, connected_, now);
    scheduler_.take_over(old.scheduler_, carry.devices, carry.group_from, now);
    const std::size_t count = std::min(carry.devices.size(), devices_.size());
    for (std::uint32_t index = 0; index < count; ++index) {
        take_device(old, index, carry.devices[index]);
    }
    take_orders(old, carry);
    // On a reconnect the old endpoint is closed in order by the host, also
    // in the middle of a connect (the committee's S2 on PR 267), and off
    // the worker's loop: no system call here (the committee on PR 271).
    if (reconnect) {
        // The new endpoint is connected at once: a back-off the old one
        // was in was earned by the old address, not the new one (the
        // committee's note on PR 267).
        backoff_ns_ = channel_->connection.reconnect_min_ns;
        next_connect_ns_ = now;
    }
    if (reconnect && old.connected_) {
        // The rules of the driver's own close apply (7.3, R-17).
        old.connected_ = false;
        ++counts_.own_closes;
        note_channel_event(ChannelEvent::CLOSED, CloseReason::RECONFIGURED);
        own_close_ = true;
        own_close_ns_ = now;
    }
    set_link(link);
    publish_states();
    old.taken_ = true;
    stepped_ = old.stepped_;
    return true;
}

void ChannelEngine::take_device(const ChannelEngine& old, std::uint32_t index,
                                const DeviceCarry& carry) noexcept {
    if (carry.from >= old.devices_.size()) {
        return;
    }
    const DeviceRun& before = old.devices_[carry.from];
    DeviceRun& run = devices_[index];
    // Every diagnostic count, whatever the row (3.2).
    run.answers = before.answers;
    run.diag = before.diag;
    run.response = before.response;
    run.events = before.events;
    run.restarts = before.restarts;
    run.logged_demoted = before.logged_demoted;
    run.logged_refusing = before.logged_refusing;
    // What is published stays published: `publish_states` writes changes.
    run.published = before.published;
    const CompiledDevice& compiled = channel_->devices[index];
    if (carry.reset) {
        // Its points NOT_INIT until read (12), or for good while disabled.
        withhold_points(index, NOT_INIT, false);
        return;
    }
    run.protocol = before.protocol;
    run.absent_noted = before.absent_noted;
    run.read_probe_ns = before.read_probe_ns;
    run.identity_ok = before.identity_ok;
    run.identity_text = before.identity_text;
    run.identity_length = before.identity_length;
    run.comm_failed = before.comm_failed;
    if (same_cycles(old.channel_->devices[carry.from].plan, compiled.plan) &&
        run.rests.size() == before.rests.size()) {
        std::copy(before.rests.begin(), before.rests.end(), run.rests.begin());
        run.any_resting = before.any_resting;
    }
    const std::size_t points =
        std::min(run.points.size(), carry.point_from.size());
    for (std::size_t point = 0; point < points; ++point) {
        const std::uint32_t from = carry.point_from[point];
        if (from < before.points.size()) {
            run.points[point].state = before.points[from].state;
        }
    }
}

bool ChannelEngine::move_order(const ChannelCarry& carry,
                               EngineOrder& order) noexcept {
    if (order.device >= carry.device_to.size()) {
        return false;
    }
    const std::uint32_t device = carry.device_to[order.device];
    if (device == NOT_CARRIED || carry.devices[device].reset) {
        return false;
    }
    if (order.read_now) {
        order.point = point_to(carry.devices[device], order.point);
        order.device = device;
        return order.point != NOT_CARRIED;
    }
    const std::vector<OutputMove>& outputs = carry.outputs[order.device];
    if (order.output >= outputs.size() || outputs[order.output].ends ||
        outputs[order.output].device == NOT_CARRIED) {
        return false;
    }
    const OutputMove& move = outputs[order.output];
    order.device = move.device;
    order.output = move.output;
    return true;
}

void ChannelEngine::take_orders(ChannelEngine& old,
                                const ChannelCarry& carry) noexcept {
    // In arrival order, so that each device's orders keep theirs (6.2).
    while (!old.orders_.empty()) {
        const std::uint64_t ticket = old.orders_.front().order.ticket;
        EngineOrder moved = old.orders_.front().order;
        if (host_ != nullptr && move_order(carry, moved)) {
            old.orders_.erase(old.orders_.begin());
            add_order(moved);
            continue;
        }
        // Checked under the old configuration and not runnable under the
        // new one: nothing is sent (the lead's B2).
        if (old.host_ != nullptr && old.host_->claim(ticket)) {
            old.finish_order(0, Answer{.status = SCADA_RESULT_ABORTED,
                                       .reason = Reason::NOT_STARTED});
        } else {
            old.orders_.erase(old.orders_.begin());
        }
    }
    // A read-back follows its output; else the next poll reads the
    // feedback.
    for (std::size_t device = 0;
         device < old.read_back_base_.size() && device < carry.outputs.size();
         ++device) {
        for (std::size_t output = 0; output < carry.outputs[device].size();
             ++output) {
            const OutputMove& move = carry.outputs[device][output];
            if (move.ends || move.device == NOT_CARRIED) {
                continue;
            }
            for (std::size_t slot = 0; slot < 2; ++slot) {
                take_read_back(
                    old, carry,
                    old.read_back_base_[device] + (2 * output) + slot,
                    read_back_base_[move.device] +
                        (2 * std::size_t{move.output}) + slot);
            }
        }
    }
}

void ChannelEngine::take_read_back(const ChannelEngine& old,
                                   const ChannelCarry& carry, std::size_t from,
                                   std::size_t into) noexcept {
    if (from >= old.read_backs_.size() || into >= read_backs_.size()) {
        return;
    }
    const ReadBack& was = old.read_backs_[from];
    if (!was.armed || was.device >= carry.device_to.size()) {
        return;
    }
    // Its request must mean the same: the source device kept, its plan's
    // cycles the same.
    const std::uint32_t source = carry.device_to[was.device];
    if (source == NOT_CARRIED || carry.devices[source].reset ||
        !same_cycles(old.channel_->devices[was.device].plan,
                     channel_->devices[source].plan)) {
        return;
    }
    const std::uint32_t point = point_to(carry.devices[source], was.point);
    if (point == NOT_CARRIED) {
        return;
    }
    ReadBack& read_back = read_backs_[into];
    read_back = was;
    read_back.device = source;
    read_back.point = point;
    read_back.handed = false;
}

}  // namespace scada::driver
