// The orders of local outputs on the scan thread (driver interface contract
// 8.8, 13.2, 13.3, 13.5; #287, D-265). Review by a person: this is command
// handling.
//
// Each cycle, per channel, before read_inputs: the orders queued are taken
// from the link's ring, with no system call (13.3; D-335), then checked
// again right before write_outputs (the device's state and epoch, the expiry,
// check 6 for an AUTO order), claimed, and written in one write_outputs call;
// two orders of one line in a cycle are written in two cycles, in the order
// they were taken. Every order claimed is answered: a refusal, or its HAL
// result. A READ_NOW of an input is answered after the cycle's read_inputs
// (8.14). "No audit, no action" is the requester's: it posts the request's
// event record before the request (TD 9.3, DI 8). The driver never sees that
// record and cannot check it, and it posts no event record of its own: the
// command thread posts the answer to the `result` queue (D-335, which
// corrects D-265).

#include "scada/common/panic.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include "command_link.h"
#include "scan_engine.h"
#include "system_tags.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

namespace scada::driver::detail {

namespace {

// The order's result of one HalWrite (13.5), and whether a first byte of it
// may have left: everything but NOT_WRITTEN uses up the write's rate
// reservation, NOT_WRITTEN releases it (8.9; the committee on 287-b2).
struct WriteAnswer {
    Answer answer{};
    bool sent = false;
};

SCADA_RT WriteAnswer answer_of(HalWriteResult result) noexcept {
    switch (result) {
        case HalWriteResult::OK:
            return {.answer = Answer{.status = SCADA_RESULT_OK}, .sent = true};
        case HalWriteResult::REFUSED:
            return {.answer = Answer{.status = SCADA_RESULT_DEVICE_ERROR,
                                     .reason = Reason::DEVICE_FAULT},
                    .sent = true};
        case HalWriteResult::UNKNOWN:
            return {.answer = Answer{.status = SCADA_RESULT_TIMEOUT,
                                     .reason = Reason::NO_RESPONSE},
                    .sent = true};
        case HalWriteResult::NOT_WRITTEN:
            break;
    }
    // NOT_WRITTEN, and any value no backend may give: nothing was written.
    return {.answer = Answer{.status = SCADA_RESULT_REJECTED,
                             .reason = Reason::COMM_FAIL},
            .sent = false};
}

// Whether the read of an input by a READ_NOW was answered by the device
// (8.14): the last sample of `point` in an OK read, unless COMM_FAIL.
SCADA_RT bool was_read(std::span<const DeliveredSample> samples,
                       std::uint32_t point) noexcept {
    bool read = false;
    for (const DeliveredSample& sample : samples) {
        if (sample.point == point) {
            read = sample.sample.outcome != driver::Outcome::COMM_FAIL;
        }
    }
    return read;
}

// The output an order names, or null when the configuration has none.
SCADA_RT const CompiledOutput* output_of(const CompiledChannel& channel,
                                         const Order& order) noexcept {
    if (order.device >= channel.devices.size()) {
        return nullptr;
    }
    const CompiledDevice& device = channel.devices[order.device];
    if (order.output >= device.outputs.size()) {
        return nullptr;
    }
    const CompiledOutput& output = device.outputs[order.output];
    return output.point < device.points.size() ? &output : nullptr;
}

SCADA_RT const WriteList& list_of(const CompiledOutput& output,
                                  OrderList list) noexcept {
    switch (list) {
        case OrderList::ON:
            return output.on;
        case OrderList::OFF:
            return output.off;
        case OrderList::VALUE:
            break;
    }
    return output.value;
}

// The raw value an order writes: its own for a VALUE step, the step's
// pattern for a FIXED one (an `on` or `off` encoding; 8.4).
SCADA_RT RawValue raw_of(const Order& order, const WriteStep& step) noexcept {
    if (step.carries == WriteStep::Carries::FIXED) {
        return RawValue{.kind = RawKind::UNSIGNED,
                        .width = step.width,
                        .pattern = step.pattern};
    }
    return RawValue{.kind = order.value.kind,
                    .width = order.value.width,
                    .pattern = order.value.pattern,
                    .number_i = order.value.number_i,
                    .number_u = order.value.number_u,
                    .number_f = order.value.number_f};
}

}  // namespace

SCADA_RT bool ScanEngine::take_orders(Channel& channel,
                                      std::int64_t now) noexcept {
    OrderLink* link = channel.served.link;
    if (link == nullptr) {
        return false;
    }
    bool posted = false;
    Order order{};
    while (link->next_order(order)) {
        // An order of another generation or configuration ends with
        // nothing sent (D-218); 0 is of the running configuration.
        if (order.generation != channel.served.generation ||
            (order.config_epoch != 0 &&
             order.config_epoch != channel.served.config_epoch)) {
            posted |=
                link->refuse(order, SCADA_RESULT_ABORTED, Reason::NOT_STARTED);
            continue;
        }
        if (order.output == NO_OUTPUT) {
            posted |= take_read(channel, order, now);
            continue;
        }
        // 2.4: the command thread admits no more than the link holds; a
        // full table is its rule broken, answered BUSY.
        if (channel.pending.size() >= channel.pending.capacity() ||
            !channel.held.hold(order)) {
            posted |= link->refuse(order, Reason::BUSY);
            continue;
        }
        channel.pending.push_back(order);
    }
    return posted;
}

SCADA_RT bool ScanEngine::take_read(Channel& channel, const Order& order,
                                    std::int64_t now) const noexcept {
    OrderLink& link = *channel.served.link;
    const CompiledChannel& compiled = *channel.served.compiled;
    if (order.device >= compiled.devices.size() ||
        order.point >= compiled.devices[order.device].points.size()) {
        return link.refuse(order, Reason::NOT_SUPPORTED);
    }
    if (!compiled.enabled || !compiled.devices[order.device].enabled) {
        return link.refuse(order, Reason::CONFIG_MISMATCH);  // check 8
    }
    if (!channel.points[channel.first_point[order.device] + order.point]
             .input) {
        // An output's line is never read back (13.2).
        return link.refuse(order, Reason::NOT_SUPPORTED);
    }
    if (stopping_) {
        return link.refuse(order, SCADA_RESULT_ABORTED, Reason::NOT_STARTED);
    }
    if (channel.state == nullptr) {
        return link.refuse(order, Reason::COMM_FAIL);  // no HAL call (13.5)
    }
    if (now >= order.request.expiry_mono_ns) {
        const Answer expired =
            judge_step(0, 1, StepEnd::EXPIRED, DecodeResult{}).answer;
        return link.refuse(order, expired.status, expired.reason);
    }
    if (channel.reads.size() >= channel.reads.capacity()) {
        return link.refuse(order, Reason::BUSY);  // check 10 broken (2.4)
    }
    channel.reads.push_back(order);
    return false;
}

SCADA_RT bool ScanEngine::answer_reads(Channel& channel,
                                       std::span<const DeliveredSample> samples,
                                       std::size_t count) noexcept {
    bool posted = false;
    const std::size_t answered = std::min(count, channel.reads.size());
    for (std::size_t index = 0; index < answered; ++index) {
        const Order& order = channel.reads[index];
        const bool read =
            was_read(samples, channel.first_point[order.device] + order.point);
        posted |= read ? channel.served.link->answer_read(order)
                       : channel.served.link->refuse(
                             order, SCADA_RESULT_TIMEOUT, Reason::NO_RESPONSE);
    }
    // Within the capacity: no allocation; those taken after a helper's
    // request was posted wait for its next read.
    channel.reads.erase(
        channel.reads.begin(),
        channel.reads.begin() + static_cast<std::ptrdiff_t>(answered));
    return posted;
}

SCADA_RT bool ScanEngine::refuse(Channel& channel, const Order& order,
                                 const Answer& answer) noexcept {
    OrderLink& link = *channel.served.link;
    if (!channel.held.claim(link, order.ticket)) {
        return false;  // the stop took it, and answered it
    }
    return channel.held.end(link,
                            OrderEnd{.ticket = order.ticket, .answer = answer});
}

SCADA_RT std::optional<Answer> ScanEngine::check_order(
    Channel& channel, const Order& order, std::int64_t now_ns) noexcept {
    const CompiledChannel& compiled = *channel.served.compiled;
    const CompiledOutput* output = output_of(compiled, order);
    if (output == nullptr || list_of(*output, order.list).size != 1) {
        // A local output's list is one write of its target line (13.5).
        return Answer{.status = SCADA_RESULT_REJECTED,
                      .reason = Reason::NOT_SUPPORTED};
    }
    if (!compiled.enabled || !compiled.devices[order.device].enabled) {
        return Answer{.status = SCADA_RESULT_REJECTED,
                      .reason = Reason::CONFIG_MISMATCH};  // 8.8
    }
    if (channel.state == nullptr) {
        // Its open failed: no HAL call (13.5; the committee on 287-b2).
        return Answer{.status = SCADA_RESULT_REJECTED,
                      .reason = Reason::COMM_FAIL};
    }
    if (now_ns >= order.request.expiry_mono_ns) {
        return judge_step(0, 1, StepEnd::EXPIRED, DecodeResult{}).answer;
    }
    // The device's state and epoch as the scan last published them (3.5,
    // 0.36; D-344): DEMOTED after a failed call, and a new epoch at every
    // change, so an order checked before a change is refused.
    const LocalDevice& device = channel.local.devices[order.device];
    if (const auto refused =
            refuse_at_execution(device.state, order.epoch != device.epoch)) {
        return refused;
    }
    // Check 6 again, right before the write (8.2 check 11, R-21): local
    // control taken while it was queued wins, and nothing is written.
    if (order.request.source == SCADA_SOURCE_AUTO &&
        !channel.served.host->auto_allowed(order.device, order.output)) {
        return Answer{.status = SCADA_RESULT_NOT_AUTHORISED,
                      .reason = Reason::LOCAL_AUTHORITY};
    }
    return std::nullopt;
}

SCADA_RT bool ScanEngine::pick_orders(Channel& channel,
                                      std::int64_t now) noexcept {
    channel.batch.clear();
    if (channel.served.link == nullptr || channel.pending.empty()) {
        return false;
    }
    const CompiledChannel& compiled = *channel.served.compiled;
    bool posted = false;
    std::size_t index = 0;
    while (index < channel.pending.size()) {
        const Order& order = channel.pending[index];
        const auto erase = [&channel, index] {
            channel.pending.erase(channel.pending.begin() +
                                  static_cast<std::ptrdiff_t>(index));
        };
        // The stop (A-2 of the SCADA review of the 287-d plan; D-254): no
        // order is written after the stop request, hold rows included. A
        // write already made in an earlier cycle was answered then.
        if (stopping_) {
            posted |= refuse(channel, order,
                             Answer{.status = SCADA_RESULT_ABORTED,
                                    .reason = Reason::NOT_STARTED});
            erase();
            continue;
        }
        const CompiledOutput* output = output_of(compiled, order);
        if (output != nullptr) {
            const std::uint32_t line =
                channel.first_point[order.device] + output->point;
            // At most one write per line in a call (13.5): a later order
            // of the line waits for the next cycle, so each line is
            // written in the order its orders were taken.
            if (std::any_of(channel.batch.begin(), channel.batch.end(),
                            [&channel, &compiled, line](std::size_t picked) {
                                const Order& other = channel.pending[picked];
                                return channel.first_point[other.device] +
                                           output_of(compiled, other)->point ==
                                       line;
                            })) {
                ++index;
                continue;
            }
        }
        if (const auto refused = check_order(channel, order, now)) {
            posted |= refuse(channel, order, *refused);
            erase();
            continue;
        }
        // Under the stop or the generation limit with an action that
        // writes, an order would undo the safe state once it is answered
        // OK: ended ABORTED NOT_STARTED with nothing sent, as an order a
        // stop or a generation change ends is (8.8; the SCADA review of
        // PR 358, S1; D-272).
        const std::uint32_t row = row_of(channel, order.device, order.output);
        if (row != NO_FAIL_SAFE_ROW && table_->refuses_orders(row)) {
            posted |= refuse(channel, order,
                             Answer{.status = SCADA_RESULT_ABORTED,
                                    .reason = Reason::NOT_STARTED});
            erase();
            continue;
        }
        channel.batch.push_back(index);
        ++index;
    }
    return posted;
}

SCADA_RT void ScanEngine::batch_writes(Channel& channel) noexcept {
    OrderLink& link = *channel.served.link;
    const CompiledChannel& compiled = *channel.served.compiled;
    channel.writes.clear();
    channel.dropped.clear();
    std::size_t kept = 0;
    for (const std::size_t index : channel.batch) {
        const Order& order = channel.pending[index];
        const CompiledOutput& output = *output_of(compiled, order);
        const std::uint32_t line =
            channel.first_point[order.device] + output.point;
        const std::uint32_t row = row_of(channel, order.device, order.output);
        if (line_has_safe_write(channel, line)) {
            // A line with a fail-safe write in this cycle is left out of
            // write_outputs (13.5); the order waits, and its superseding is
            // taken back, since it was not written.
            if (row != NO_FAIL_SAFE_ROW) {
                table_->order_answered(row, false);
            }
            continue;
        }
        // The claim at its first byte: the stop that took it first answered
        // it, and nothing of it is written.
        if (!channel.held.claim(link, order.ticket)) {
            channel.dropped.push_back(index);
            if (row != NO_FAIL_SAFE_ROW) {
                table_->order_answered(row, false);
            }
            continue;
        }
        const WriteList& list = list_of(output, order.list);
        channel.writes.push_back(HalWrite{
            .point = line, .value = raw_of(order, list.steps.front())});
        channel.batch[kept++] = index;
    }
    channel.batch.resize(kept);
}

SCADA_RT bool ScanEngine::answer_writes(Channel& channel, HalStatus status,
                                        std::int64_t first_sent,
                                        std::int64_t last_sent) noexcept {
    OrderLink& link = *channel.served.link;
    bool posted = false;
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    for (std::size_t write = 0; write < channel.batch.size(); ++write) {
        const Order& order = channel.pending[channel.batch[write]];
        const HalWriteResult result = channel.results[write];
        settle_target(channel, order, result);
        if (write < channel.batch_answered.size() &&
            channel.batch_answered[write] != 0) {
            // Answered TIMEOUT at its expiry while it was out (D-359): the
            // line's level is settled above, and nothing is answered again.
            continue;
        }
        note_result(channel, status, result);
        const std::uint32_t row = row_of(channel, order.device, order.output);
        if (row != NO_FAIL_SAFE_ROW) {
            table_->order_answered(row, result == HalWriteResult::OK);
        }
        const WriteAnswer answered = answer_of(result);
        // Posted after the write, never before (the committee on 287-b2).
        posted |= channel.held.end(
            link, OrderEnd{.ticket = order.ticket,
                           .answer = answered.answer,
                           .first_sent_ns = answered.sent ? first_sent : 0,
                           .last_sent_ns = answered.sent ? last_sent : 0,
                           .sent = answered.sent});
    }
    tags.delivery_ends();
    return posted;
}

SCADA_RT bool ScanEngine::write_orders(Channel& channel) noexcept {
    if (channel.served.link == nullptr || channel.batch.empty()) {
        return false;
    }
    batch_writes(channel);
    if (channel.writes.empty()) {
        return apply_writes(channel, HalStatus::OK, 0, 0, 0);
    }
    // Within the reserved capacity: no allocation. NOT_WRITTEN until the
    // backend says otherwise: a GONE call keeps the results it set (13.5;
    // D-351).
    channel.results.assign(channel.writes.size(), HalWriteResult::NOT_WRITTEN);
    const std::int64_t first_sent = clock_->monotonic_ns();
    // A set_safe_state of this cycle that answered GONE ended the channel:
    // no call, and its orders are answered as not written.
    HalStatus status = HalStatus::GONE;
    if (channel.state != nullptr) {
        status =
            hal_->write_outputs(*channel.served.compiled, scan_state(channel),
                                channel.writes, channel.results);
    }
    const std::int64_t last_sent = clock_->monotonic_ns();
    return apply_writes(channel, status, first_sent, last_sent,
                        last_sent - first_sent);
}

SCADA_RT bool ScanEngine::apply_writes(Channel& channel, HalStatus status,
                                       std::int64_t first_sent,
                                       std::int64_t last_sent,
                                       std::int64_t duration_ns) noexcept {
    bool posted = false;
    if (!channel.writes.empty()) {
        // No call was made when a GONE of this cycle had ended the channel.
        const bool called = channel.state != nullptr;
        if (called) {
            channel.counters->orders_written.fetch_add(
                channel.writes.size(), std::memory_order_relaxed);
        }
        if (duration_ns > SLOW_HAL_CALL_NS) {
            channel.counters->slow_calls.fetch_add(1,
                                                   std::memory_order_relaxed);
        }
        if (status != HalStatus::OK) {
            // The channel was not usable. Each write keeps the result the
            // backend gave its line, NOT_WRITTEN where it gave none, so that
            // an order that moved its line is not answered as not sent.
            // FAILED: a line that failed is UNKNOWN beside others that are
            // OK (D-411). GONE: the writes before the failing line request
            // keep theirs, the rest are NOT_WRITTEN (the committee on #525;
            // D-351). A helper channel's GONE is still a failed call
            // (107-f2), and its results are taken as nothing written.
            if (called) {
                channel.counters->write_failures.fetch_add(
                    1, std::memory_order_relaxed);
            }
            channel.hal_ok = false;
            if (status == HalStatus::GONE && channel.on_helper) {
                std::fill(channel.results.begin(), channel.results.end(),
                          HalWriteResult::NOT_WRITTEN);
            }
        }
        if (called) {
            // Before a GONE ends the channel, which forgets every level.
            count_writes(channel, status, channel.writes, channel.results,
                         last_sent);
        }
        if (status != HalStatus::OK) {
            // Before the orders are answered, so that a requester that sees
            // the refusal finds the device DEMOTED (3.5, D-344), or
            // CONNECTING when the call ended the channel (13.5; D-351).
            if (ends_gone(channel, status)) {
                posted = end_gone(channel, channel.reads.size());
            } else if (called) {
                demote(channel);
            }
        }
        posted |= answer_writes(channel, status, first_sent, last_sent);
    }
    // The written orders and the ones the stop took leave the queue, the
    // highest index first so the others stay where they are.
    channel.dropped.insert(channel.dropped.end(), channel.batch.begin(),
                           channel.batch.end());
    std::sort(channel.dropped.begin(), channel.dropped.end(), std::greater<>());
    for (const std::size_t index : channel.dropped) {
        if (index >= channel.pending.size()) {
            // A place the queue no longer has: a broken invariant (the C++
            // review of PR 590), never undefined behaviour.
            panic("an order's place in the scan's queue is out of range");
        }
        channel.pending.erase(channel.pending.begin() +
                              static_cast<std::ptrdiff_t>(index));
    }
    channel.batch.clear();
    channel.batch_answered.clear();
    return posted;
}

SCADA_RT void ScanEngine::settle_target(Channel& channel, const Order& order,
                                        HalWriteResult result) noexcept {
    const CompiledOutput& output = *output_of(*channel.served.compiled, order);
    settle_point(channel, order.device, output.point, result,
                 order.value.written);
}

SCADA_RT void ScanEngine::settle_point(Channel& channel, std::uint32_t device,
                                       std::uint32_t point_index,
                                       HalWriteResult result,
                                       const TagValue& written) noexcept {
    const CompiledPoint& point =
        channel.served.compiled->devices[device].points[point_index];
    // A channel ended by a GONE call of this cycle: its tags stay 5.2's
    // ABSENT while it is gone (the committee on #525; D-351).
    if (!point.rules.has_tag || channel.gone) {
        return;
    }
    const std::uint32_t index = channel.first_point[device] + point_index;
    PointState& state = channel.states[index];
    if (result == HalWriteResult::OK) {
        // Written, not confirmed (8.10), for every local target, rw or wo:
        // a local output is never read back (13.2), so an OK is the only
        // news of its level, and it settles an earlier UNKNOWN. UNCERTAIN
        // with LOCAL_TIME, never GOOD; the source time is the time of the
        // OK (the SCADA review of PR 332). A fail-safe write is settled the
        // same way (13.5, 0.16; D-272).
        state.value = written;
        state.quality = tag::Quality::UNCERTAIN;
        state.flags = SCADA_FLAG_LOCAL_TIME;
    } else if (result == HalWriteResult::UNKNOWN) {
        // The line's level is not known until a later write settles it: a
        // local output is never read back (13.2, 0.16). BAD with COMM_FAIL,
        // the last value kept.
        state.quality = tag::Quality::BAD;
        state.flags = SCADA_FLAG_COMM_FAIL;
    } else {
        return;
    }
    state.source_time_ns = clock_->realtime_ns();
    processed_ = ProcessedSample{
        .write_tag = true,
        .tag = TagWrite{.value = state.value,
                        .quality = state.quality,
                        .flags = state.flags,
                        .source_time_ns = state.source_time_ns}};
    write(channel, index);
}

SCADA_RT void ScanEngine::note_result(Channel& channel, HalStatus status,
                                      HalWriteResult result) noexcept {
    // A NOT_WRITTEN from a call that succeeded, on a channel that reads
    // usable: the HAL and the channel's state disagree (D-272). An OK ends
    // it; a call that failed makes the channel unusable, which agrees.
    std::atomic<bool>& disagrees = channel.counters->disagrees;
    if (result == HalWriteResult::OK) {
        disagrees.store(false, std::memory_order_relaxed);
    } else if (result == HalWriteResult::NOT_WRITTEN &&
               status == HalStatus::OK && channel.hal_ok) {
        disagrees.store(true, std::memory_order_relaxed);
    }
}

}  // namespace scada::driver::detail
