// The scan's side of a helper channel (driver interface contract 13.1,
// 13.5; D-359): the calls a channel's helper makes are posted to it in a
// request and their answers applied, one exchange in flight at a time, by
// the same code that applies the scan thread's own calls. The fail-safe
// table, the orders and every tag write stay on the scan thread. Review by
// a person: command handling, fail-safe output behaviour.
#include "scan_engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "command_link.h"
#include "fail_safe.h"
#include "helper_mailbox.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/scada_tag.h"
#include "system_tags.h"

namespace scada::driver::detail {

namespace {

// Copies the first `count` results of `from` into `into`, within its
// reserved capacity (no allocation); `count` is at most what was posted.
SCADA_RT void take_results(std::span<const HalWriteResult> from,
                           std::size_t count,
                           std::vector<HalWriteResult>& into) noexcept {
    const std::size_t taken = std::min(count, from.size());
    into.resize(taken);
    std::copy_n(from.begin(), taken, into.begin());
}

}  // namespace

SCADA_RT bool ScanEngine::helper_cycle(Channel& channel) noexcept {
    HelperMailbox& mailbox = *channel.served.mailbox;
    bool posted = false;
    std::int64_t now = clock_->monotonic_ns();
    if (mailbox.in_flight()) {
        if (const HelperResult* result = mailbox.take()) {
            // A late result after a stall is applied for what it says
            // (D-359): an OK read counts toward the return to RUNNING.
            channel.stalled = false;
            channel.counters->helper_stalled.store(false,
                                                   std::memory_order_relaxed);
            posted |= apply_result(channel, *result, now);
        } else {
            posted |= expire_in_flight(channel, now, false);
            // Per call (DI 13.1; D-359): from the later of the post and
            // the start of the helper's call in progress, so that a
            // request of three calls, each within its bound, is no stall.
            const std::int64_t since =
                std::max(channel.posted_ns, mailbox.call_started());
            if (!channel.stalled && now - since >= channel.stall_after_ns) {
                posted |= stall(channel, now);
            }
        }
    }
    if (mailbox.in_flight()) {
        posted |= sweep_pending(channel, now);
    }
    now = clock_->monotonic_ns();
    const bool idle = !mailbox.in_flight() && channel.state != nullptr;
    if (idle) {
        // The orders are picked only between exchanges, so that the batch
        // in flight keeps its places in `pending`: while one is out,
        // take_orders only appends (D-359).
        posted |= pick_orders(channel, now);
        for (const std::size_t index : channel.batch) {
            const Order& order = channel.pending[index];
            const std::uint32_t row =
                row_of(channel, order.device, order.output);
            if (row != NO_FAIL_SAFE_ROW) {
                table_->order_accepted(row, now, order.request.source);
            }
        }
    }
    // The rows are evaluated every cycle, an exchange in flight or not:
    // their conditions are measured in time (8.13).
    const bool usable = channel.state != nullptr && channel.hal_ok;
    for (const std::uint32_t row : channel.rows) {
        const FailSafePlace& place = places_[row];
        FailSafeRead read{};
        channel.served.host->fail_safe_read(place.device, place.output, now,
                                            read);
        table_->evaluate(
            row, now,
            FailSafeInput{.mode = read.mode,
                          .control = read.control,
                          .device_usable = usable,
                          .heartbeat_timeout_ns = read.heartbeat_timeout_ns});
    }
    if (idle) {
        post_request(channel, now);
    }
    publish_fail_safe_states(channel);
    check_staleness(channel, now);
    return posted;
}

SCADA_RT void ScanEngine::post_request(Channel& channel,
                                       std::int64_t now) noexcept {
    HelperMailbox& mailbox = *channel.served.mailbox;
    build_safe_writes(channel, now);
    channel.writes.clear();
    channel.dropped.clear();
    if (channel.served.link != nullptr && !channel.batch.empty()) {
        batch_writes(channel);
    }
    HelperRequest& request = mailbox.request();
    // The mailbox holds a write per point of the channel: at most one per
    // line in a call (13.5), so every write fits.
    request.safe_count =
        std::min(channel.safe_writes.size(), request.safe.size());
    std::copy_n(channel.safe_writes.begin(), request.safe_count,
                request.safe.begin());
    request.write_count =
        std::min(channel.writes.size(), request.writes.size());
    std::copy_n(channel.writes.begin(), request.write_count,
                request.writes.begin());
    request.read = true;
    // Within the reserved capacity: no allocation.
    channel.batch_answered.assign(channel.batch.size(), 0);
    channel.posted_reads = channel.reads.size();
    channel.posted_ns = now;
    mailbox.post(now);
}

SCADA_RT bool ScanEngine::apply_result(Channel& channel,
                                       const HelperResult& result,
                                       std::int64_t now) noexcept {
    bool posted = false;
    if (!channel.safe_writes.empty()) {
        take_results(result.safe_results, channel.safe_writes.size(),
                     channel.safe_results);
        const HalStatus status =
            result.safe.made ? result.safe.status : HalStatus::FAILED;
        apply_safe(channel, status, channel.posted_ns, now,
                   result.safe.duration_ns);
        // As on the scan thread: after the rows took their results, the
        // channel ends; the helper made no call after this one (D-406).
        if (ends_gone(channel, status)) {
            posted |= end_gone(channel, channel.reads.size());
        }
    }
    if (!channel.batch.empty() || !channel.dropped.empty()) {
        take_results(result.write_results, channel.writes.size(),
                     channel.results);
        // A set_safe_state that answered GONE ended the channel: no write
        // call was made, and its orders are answered as not written.
        HalStatus status = HalStatus::GONE;
        if (channel.state != nullptr) {
            status = result.write.made || channel.writes.empty()
                         ? result.write.status
                         : HalStatus::FAILED;
        }
        posted |= apply_writes(channel, status, channel.posted_ns, now,
                               result.write.duration_ns);
    }
    if (result.read.made && channel.state != nullptr) {
        posted |= apply_read(
            channel, result.read.status,
            std::span<const DeliveredSample>(result.samples)
                .first(std::min(result.sample_count, result.samples.size())),
            result.dropped, result.times, result.read.duration_ns,
            channel.posted_reads);
    }
    channel.posted_reads = 0;
    return posted;
}

SCADA_RT bool ScanEngine::expire_in_flight(Channel& channel, std::int64_t now,
                                           bool all) noexcept {
    if (channel.served.link == nullptr) {
        return false;
    }
    OrderLink& link = *channel.served.link;
    bool posted = false;
    for (std::size_t write = 0; write < channel.batch.size(); ++write) {
        if (write >= channel.batch_answered.size() ||
            channel.batch_answered[write] != 0) {
            continue;
        }
        const Order& order = channel.pending[channel.batch[write]];
        if (!all && now < order.request.expiry_mono_ns) {
            continue;
        }
        // Handed to the helper, so sent; its answer is not known yet, and
        // the late result answers nothing more (D-359).
        channel.batch_answered[write] = 1;
        const std::uint32_t row = row_of(channel, order.device, order.output);
        if (row != NO_FAIL_SAFE_ROW) {
            table_->order_answered(row, false);
        }
        posted |= channel.held.end(
            link, OrderEnd{.ticket = order.ticket,
                           .answer = Answer{.status = SCADA_RESULT_TIMEOUT,
                                            .reason = Reason::NO_RESPONSE},
                           .first_sent_ns = channel.posted_ns,
                           .last_sent_ns = channel.posted_ns,
                           .sent = true});
    }
    return posted;
}

SCADA_RT bool ScanEngine::stall(Channel& channel, std::int64_t now) noexcept {
    channel.stalled = true;
    channel.counters->helper_stalls.fetch_add(1, std::memory_order_relaxed);
    channel.counters->helper_stalled.store(true, std::memory_order_relaxed);
    // The orders out: sent, with no answer within the bound.
    bool posted = expire_in_flight(channel, now, true);
    // A failed read_inputs (13.1, 0.38; D-344): the inputs COMM_FAIL, the
    // devices DEMOTED with a new epoch, the rows unusable and so PENDING,
    // with no refusal counted. The READ_NOWs it carried are answered as
    // after a failed read, and not again by its late result.
    const SampleTimes times{.receive_time_ns = clock_->realtime_ns(),
                            .receive_mono_ns = now};
    posted |= apply_read(channel, HalStatus::FAILED,
                         std::span<const DeliveredSample>(), 0, times,
                         now - channel.posted_ns, channel.posted_reads);
    channel.posted_reads = 0;
    return posted;
}

SCADA_RT bool ScanEngine::sweep_pending(Channel& channel,
                                        std::int64_t now) noexcept {
    if (channel.served.link == nullptr) {
        return false;
    }
    bool posted = false;
    std::size_t index = 0;
    while (index < channel.pending.size()) {
        const Order& order = channel.pending[index];
        // The batch's, and those the stop claimed at the post (`dropped`):
        // both leave `pending` when the result is applied (apply_writes).
        const bool out =
            std::find(channel.batch.begin(), channel.batch.end(), index) !=
                channel.batch.end() ||
            std::find(channel.dropped.begin(), channel.dropped.end(), index) !=
                channel.dropped.end();
        if (out || order.device >= channel.local.devices.size()) {
            ++index;  // the exchange's, or one the pick refuses
            continue;
        }
        // Only what cannot change before the pick: an expiry passed, or a
        // device whose state or epoch refuses it for good (3.5). Check 6
        // and the fail-safe rules are the pick's, at the write.
        std::optional<Answer> refused;
        if (now >= order.request.expiry_mono_ns) {
            refused = judge_step(0, 1, StepEnd::EXPIRED, DecodeResult{}).answer;
        } else {
            const LocalDevice& device = channel.local.devices[order.device];
            refused =
                refuse_at_execution(device.state, order.epoch != device.epoch);
        }
        if (!refused) {
            ++index;
            continue;
        }
        posted |= refuse(channel, order, *refused);
        // Within the capacity: no allocation. The places of the batch and
        // of `dropped` follow (the C++ review of PR 590).
        channel.pending.erase(channel.pending.begin() +
                              static_cast<std::ptrdiff_t>(index));
        for (std::size_t& picked : channel.batch) {
            if (picked > index) {
                --picked;
            }
        }
        for (std::size_t& taken : channel.dropped) {
            if (taken > index) {
                --taken;
            }
        }
    }
    return posted;
}

}  // namespace scada::driver::detail
