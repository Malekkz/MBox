// The fail-safe writes of local outputs in the scan cycle (driver interface
// contract 8.13, 13.4, 13.5; #287 slice 287-c2, D-272). Review by a person:
// fail-safe output behaviour, and command handling where an order
// supersedes a fail-safe write.
//
// Per channel, after the orders are checked and before any is written:
// each order to be written ends control lost of its output; every row of
// the channel is evaluated with what the host reads of its mode and its
// controller; the writes due go out in one set_safe_state call; the
// target's tag and `<output>.failsafe` follow. A fail-safe write waits for
// no audit record (8.13.5): its journal ring is best-effort.

#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/types.h"

#include "channel_end.h"
#include "channel_opener.h"
#include "command_link.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "scan_engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace scada::driver::detail {

SCADA_RT RawValue fail_safe_raw(const CompiledPoint& point,
                                const CompiledOutput& output,
                                const OrderChoice& choice) noexcept {
    const WriteList* list = &output.value;
    if (choice.list == OrderList::ON) {
        list = &output.on;
    } else if (choice.list == OrderList::OFF) {
        list = &output.off;
    }
    if (list->size > 0 &&
        list->steps.front().carries == WriteStep::Carries::FIXED) {
        const WriteStep& step = list->steps.front();
        return RawValue{.kind = RawKind::UNSIGNED,
                        .width = step.width,
                        .pattern = step.pattern};
    }
    return RawValue{.kind = write_rules(point, output).raw_kind,
                    .width = choice.width,
                    .pattern = choice.pattern};
}

namespace {

// What the target shows after an OK of `choice`: the safe or the release
// value the compile kept (D-272).
SCADA_RT const TagValue& shown_of(const OutputFailSafe& fail_safe,
                                  const OrderChoice& choice) noexcept {
    if (fail_safe.safe && fail_safe.safe->list == choice.list &&
        fail_safe.safe->pattern == choice.pattern &&
        fail_safe.safe->width == choice.width) {
        return fail_safe.safe_shown;
    }
    return fail_safe.release_shown;
}

}  // namespace

SCADA_RT void ScanEngine::take_fail_safe_requests(std::int64_t now) noexcept {
    if (shutdown_requested_.exchange(false, std::memory_order_acq_rel)) {
        table_->shutdown(now);
        stopping_ = true;
    }
    if (end_requested_.exchange(false, std::memory_order_acq_rel)) {
        for (std::uint32_t row = 0; row < end_rows_.size(); ++row) {
            if (end_rows_[row] != 0) {
                table_->end(row, now);
            }
        }
        ending_ = true;
        stopping_ = true;
    }
    if (generation_requested_.exchange(false, std::memory_order_acq_rel)) {
        table_->generation_limit(now);
    }
}

void ScanEngine::request_channel_end(const ChannelEnd& end) noexcept {
    for (std::size_t row = 0; row < end_rows_.size(); ++row) {
        const FailSafePlace& place = places_[row];
        const OutputAt ends_at{.channel = place.channel,
                               .device = place.device,
                               .output = place.output};
        const bool ends =
            end.every || std::ranges::find(end.gone, ends_at) != end.gone.end();
        end_rows_[row] = ends ? 1 : 0;
    }
    end_requested_.store(true, std::memory_order_release);
}

bool ScanEngine::fail_safe_ending(std::uint32_t row) const noexcept {
    return row < places_.size() && table_->ending(row);
}

SCADA_RT void ScanEngine::publish_stop() noexcept {
    if (!stopping_) {
        return;
    }
    bool settled = true;
    for (const Channel& channel : channels_) {
        if (channel.state == nullptr) {
            // Never opened: not waited for, unless a state was handed over
            // that this cycle did not take over yet.
            const ChannelSlot* const slot = channel.served.slot;
            if (slot != nullptr && slot->state() != nullptr) {
                settled = false;
            }
            continue;
        }
        for (const std::uint32_t row : channel.rows) {
            // A row that does not end keeps its own condition, which the
            // end of its channel does not wait for.
            if (table_->state(row) == FailSafeState::PENDING &&
                (!ending_ || table_->ending(row))) {
                settled = false;
            }
        }
    }
    stop_cycles_.fetch_add(1, std::memory_order_relaxed);
    stop_settled_.store(settled, std::memory_order_release);
}

const CompiledOutput* ScanEngine::output_at(
    const OutputAt& place) const noexcept {
    if (place.channel >= channels_.size()) {
        return nullptr;
    }
    const CompiledChannel& channel = *channels_[place.channel].served.compiled;
    if (!channel.enabled || place.device >= channel.devices.size()) {
        return nullptr;
    }
    const CompiledDevice& device = channel.devices[place.device];
    if (!device.enabled || place.output >= device.outputs.size() ||
        device.outputs[place.output].point >= device.points.size()) {
        return nullptr;
    }
    return &device.outputs[place.output];
}

std::optional<TagValue> ScanEngine::last_level(
    const OutputAt& place) const noexcept {
    const CompiledOutput* const output = output_at(place);
    if (output == nullptr) {
        return std::nullopt;
    }
    const Channel& channel = channels_[place.channel];
    // The tag's state, not `written`: LEVEL is what the operator's tag shows,
    // in its type and after `invert`, while `written` is the raw value the
    // HAL got, for the reopen. LocalStopTest pins both (AWriteOfUnknown...,
    // TheRecordOfAGoneOutput...).
    const PointState& state =
        channel.states[channel.first_point[place.device] + output->point];
    if (state.quality == tag::Quality::BAD) {
        return std::nullopt;
    }
    return state.value;
}

std::optional<RawValue> ScanEngine::last_written(
    const OutputAt& place) const noexcept {
    const CompiledOutput* const output = output_at(place);
    if (output == nullptr) {
        return std::nullopt;
    }
    const Channel& channel = channels_[place.channel];
    return channel.written[channel.first_point[place.device] + output->point];
}

std::optional<OutputSeed> ScanEngine::output_seed(
    const OutputAt& place) const noexcept {
    const CompiledOutput* const output = output_at(place);
    if (output == nullptr) {
        return std::nullopt;
    }
    const Channel& channel = channels_[place.channel];
    const std::size_t index = channel.first_point[place.device] + output->point;
    return OutputSeed{.state = channel.states[index],
                      .written = channel.written[index]};
}

const CompiledOutput* ScanEngine::fail_safe_output(
    std::uint32_t row) const noexcept {
    return row < places_.size() ? &table_->output(row) : nullptr;
}

std::size_t ScanEngine::journal_not_applied(std::int64_t now) noexcept {
    std::size_t count = 0;
    for (std::uint32_t row = 0; row < places_.size(); ++row) {
        if ((!ending_ || table_->ending(row)) &&
            table_->not_applied(row, now)) {
            ++count;
        }
    }
    return count;
}

SCADA_RT std::uint32_t ScanEngine::row_of(const Channel& channel,
                                          std::uint32_t device,
                                          std::uint32_t output) noexcept {
    if (device >= channel.first_output.size()) {
        return NO_FAIL_SAFE_ROW;
    }
    const std::size_t index =
        static_cast<std::size_t>(channel.first_output[device]) + output;
    const std::size_t end = device + 1 < channel.first_output.size()
                                ? channel.first_output[device + 1]
                                : channel.row_of.size();
    return index < end ? channel.row_of[index] : NO_FAIL_SAFE_ROW;
}

SCADA_RT bool ScanEngine::line_has_safe_write(const Channel& channel,
                                              std::uint32_t line) noexcept {
    return std::any_of(
        channel.safe_writes.begin(), channel.safe_writes.end(),
        [line](const HalWrite& write) { return write.point == line; });
}

SCADA_RT bool ScanEngine::fail_safe_cycle(Channel& channel,
                                          std::int64_t now) noexcept {
    bool posted = pick_orders(channel, now);
    // An order to be written this cycle supersedes control lost of its
    // output before the rows are evaluated, so only the order is written
    // (8.13.2, 13.5). Only an order actually picked counts: one refused at
    // execution does not (the SCADA review of the 287-c2 plan).
    for (const std::size_t index : channel.batch) {
        const Order& order = channel.pending[index];
        const std::uint32_t row = row_of(channel, order.device, order.output);
        if (row != NO_FAIL_SAFE_ROW) {
            table_->order_accepted(row, now);
        }
    }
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
    posted |= send_safe_writes(channel, now);
    posted |= write_orders(channel);
    publish_fail_safe_states(channel);
    return posted;
}

SCADA_RT bool ScanEngine::send_safe_writes(Channel& channel,
                                           std::int64_t now) noexcept {
    build_safe_writes(channel, now);
    if (channel.safe_writes.empty()) {
        return false;
    }
    // Within the reserved capacity: no allocation. NOT_WRITTEN until the
    // backend says otherwise, as for the orders (D-351).
    channel.safe_results.assign(channel.safe_writes.size(),
                                HalWriteResult::NOT_WRITTEN);
    const std::int64_t first_sent = clock_->monotonic_ns();
    const HalStatus status =
        hal_->set_safe_state(*channel.served.compiled, scan_state(channel),
                             channel.safe_writes, channel.safe_results);
    const std::int64_t last_sent = clock_->monotonic_ns();
    apply_safe(channel, status, first_sent, last_sent, last_sent - first_sent);
    // After the rows took their results: the end then finds each as the
    // call left it (13.5; D-351). The orders of the cycle are not written,
    // and are answered after it (write_orders).
    return ends_gone(channel, status) &&
           end_gone(channel, channel.reads.size());
}

SCADA_RT void ScanEngine::build_safe_writes(Channel& channel,
                                            std::int64_t now) noexcept {
    channel.safe_writes.clear();
    channel.safe_rows.clear();
    channel.safe_attempts.clear();
    channel.safe_shown.clear();
    channel.safe_expiry.clear();
    if (channel.state == nullptr) {
        return;  // never usable: `due` gives nothing (13.5)
    }
    const CompiledChannel& compiled = *channel.served.compiled;
    for (const std::uint32_t row : channel.rows) {
        if (!table_->would_send(row, now)) {
            continue;
        }
        // A limited target's write needs a grant of its budget first
        // (CS `write_limits`, 8.13.4; D-272): asked for, it goes at a later
        // cycle; with the day's budget spent, the row is FAILED.
        std::int64_t expiry = 0;
        const std::uint32_t slot = slot_of_row_[row];
        if (slot != NO_BUDGET) {
            bool asked = false;
            const BudgetTake take = budgets_->take(slot, expiry, asked);
            if (take == BudgetTake::WAIT) {
                budget_asked_ = budget_asked_ || asked;
                continue;
            }
            if (take == BudgetTake::SPENT) {
                table_->limit_spent(row, now);
                continue;
            }
        }
        FailSafeWrite write{};
        if (!table_->due(row, now, write)) {
            // Never: would_send held. A grant taken is posted unused all
            // the same, so that its reservation cannot stay held (the C++
            // review of PR 358).
            if (slot != NO_BUDGET && expiry != 0) {
                budgets_->used(slot, false, 0, expiry);
            }
            continue;
        }
        const FailSafePlace& place = places_[row];
        const CompiledOutput& output = table_->output(row);
        const CompiledPoint& point =
            compiled.devices[place.device].points[output.point];
        channel.safe_writes.push_back(
            HalWrite{.point = channel.first_point[place.device] + output.point,
                     .value = fail_safe_raw(point, output, write.choice)});
        channel.safe_rows.push_back(row);
        channel.safe_attempts.push_back(table_->attempt(row));
        channel.safe_shown.push_back(&shown_of(output.fail_safe, write.choice));
        channel.safe_expiry.push_back(expiry);
    }
}

SCADA_RT void ScanEngine::apply_safe(Channel& channel, HalStatus status,
                                     std::int64_t first_sent,
                                     std::int64_t last_sent,
                                     std::int64_t duration_ns) noexcept {
    channel.counters->safe_writes.fetch_add(channel.safe_writes.size(),
                                            std::memory_order_relaxed);
    if (duration_ns > SLOW_HAL_CALL_NS) {
        channel.counters->slow_calls.fetch_add(1, std::memory_order_relaxed);
    }
    if (status != HalStatus::OK) {
        channel.counters->safe_failures.fetch_add(1, std::memory_order_relaxed);
        channel.hal_ok = false;
        // As for the orders: a GONE call keeps the results of the writes
        // before its failing line request (D-351); a helper channel's GONE
        // is still a failed call (107-f2).
        if (status != HalStatus::GONE || channel.on_helper) {
            std::fill(channel.safe_results.begin(), channel.safe_results.end(),
                      HalWriteResult::NOT_WRITTEN);
        }
    }
    count_writes(channel, status, channel.safe_writes, channel.safe_results,
                 last_sent);
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    for (std::size_t index = 0; index < channel.safe_rows.size(); ++index) {
        const std::uint32_t row = channel.safe_rows[index];
        const HalWriteResult result = channel.safe_results[index];
        const FailSafePlace& place = places_[row];
        const CompiledOutput& output = table_->output(row);
        note_result(channel, status, result);
        if (table_->attempt(row) == channel.safe_attempts[index]) {
            table_->result(row, last_sent, result);
        } else {
            // The row changed while its write was out (a helper's late
            // result, D-359): no row is settled by it, and the audit shows
            // a write that no current condition asked for. On the scan
            // thread the answer is never late.
            table_->late(row, last_sent, result);
        }
        if (const std::uint32_t slot = slot_of_row_[row]; slot != NO_BUDGET) {
            // A write counts when its first byte is sent: everything but
            // NOT_WRITTEN (8.9).
            budgets_->used(slot, result != HalWriteResult::NOT_WRITTEN,
                           first_sent, channel.safe_expiry[index]);
        }
        // The 0.16 tag rules hold for a fail-safe write as for an order's.
        settle_point(channel, place.device, output.point, result,
                     *channel.safe_shown[index]);
    }
    tags.delivery_ends();
}

SCADA_RT void ScanEngine::publish_fail_safe_states(Channel& channel) noexcept {
    bool begun = false;
    TagSink& tags = *channel.served.tags;
    for (const std::uint32_t row : channel.rows) {
        const auto now_state = static_cast<std::uint8_t>(table_->state(row));
        // A row no longer trying gives back a grant it did not use, and
        // drops a wish or a spent budget, so a new condition asks afresh.
        if (const std::uint32_t slot = slot_of_row_[row];
            slot != NO_BUDGET &&
            now_state != static_cast<std::uint8_t>(FailSafeState::PENDING)) {
            budgets_->give_back(slot);
        }
        if (now_state == shown_[row]) {
            continue;
        }
        if (now_state == static_cast<std::uint8_t>(FailSafeState::FAILED)) {
            failures_.fetch_add(1, std::memory_order_relaxed);
        }
        shown_[row] = now_state;
        published_[row].store(now_state, std::memory_order_release);
        if (!begun) {
            tags.delivery_begins();
            begun = true;
        }
        const FailSafePlace& place = places_[row];
        tags.fail_safe_state(place.device, place.output, now_state);
    }
    if (begun) {
        tags.delivery_ends();
    }
}

}  // namespace scada::driver::detail
