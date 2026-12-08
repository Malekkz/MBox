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
#include "scada/driver/tag_value.h"

#include "command_link.h"
#include "fail_safe.h"
#include "scan_engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace scada::driver::detail {

namespace {

// The raw value a fail-safe order writes (8.4): an `on` or `off` list's
// fixed pattern, or the configured value's pattern in the raw type the
// output writes.
SCADA_RT RawValue safe_raw(const CompiledPoint& point,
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
    }
    if (generation_requested_.exchange(false, std::memory_order_acq_rel)) {
        table_->generation_limit(now);
    }
}

SCADA_RT std::uint32_t ScanEngine::row_of(const Channel& channel,
                                          std::uint32_t device,
                                          std::uint32_t output) const noexcept {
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

SCADA_RT bool ScanEngine::line_has_safe_write(
    const Channel& channel, std::uint32_t line) const noexcept {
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
    const bool usable = channel.served.state != nullptr && channel.hal_ok;
    for (const std::uint32_t row : channel.rows) {
        const FailSafePlace& place = places_[row];
        FailSafeRead read{};
        channel.served.host->fail_safe_read(place.device, place.output, now,
                                            read);
        table_->evaluate(row, now,
                         FailSafeInput{.mode = read.mode,
                                       .control = read.control,
                                       .device_usable = usable});
    }
    send_safe_writes(channel, now);
    posted |= write_orders(channel);
    publish_fail_safe_states(channel);
    return posted;
}

SCADA_RT void ScanEngine::send_safe_writes(Channel& channel,
                                           std::int64_t now) noexcept {
    channel.safe_writes.clear();
    channel.safe_rows.clear();
    channel.safe_shown.clear();
    if (channel.served.state == nullptr) {
        return;  // never usable: `due` gives nothing (13.5)
    }
    const CompiledChannel& compiled = *channel.served.compiled;
    for (const std::uint32_t row : channel.rows) {
        FailSafeWrite write{};
        if (!table_->due(row, now, write)) {
            continue;
        }
        const FailSafePlace& place = places_[row];
        const CompiledOutput& output = table_->output(row);
        const CompiledPoint& point =
            compiled.devices[place.device].points[output.point];
        channel.safe_writes.push_back(
            HalWrite{.point = channel.first_point[place.device] + output.point,
                     .value = safe_raw(point, output, write.choice)});
        channel.safe_rows.push_back(row);
        channel.safe_shown.push_back(&shown_of(output.fail_safe, write.choice));
    }
    if (channel.safe_writes.empty()) {
        return;
    }
    // Within the reserved capacity: no allocation.
    channel.safe_results.resize(channel.safe_writes.size());
    const std::int64_t first_sent = clock_->monotonic_ns();
    const HalStatus status =
        hal_->set_safe_state(compiled, *channel.served.state,
                             channel.safe_writes, channel.safe_results);
    const std::int64_t last_sent = clock_->monotonic_ns();
    channel.counters->safe_writes.fetch_add(channel.safe_writes.size(),
                                            std::memory_order_relaxed);
    if (last_sent - first_sent > SLOW_HAL_CALL_NS) {
        channel.counters->slow_calls.fetch_add(1, std::memory_order_relaxed);
    }
    if (status != HalStatus::OK) {
        channel.counters->safe_failures.fetch_add(1, std::memory_order_relaxed);
        channel.hal_ok = false;
        std::fill(channel.safe_results.begin(), channel.safe_results.end(),
                  HalWriteResult::NOT_WRITTEN);
    }
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    for (std::size_t index = 0; index < channel.safe_rows.size(); ++index) {
        const std::uint32_t row = channel.safe_rows[index];
        const HalWriteResult result = channel.safe_results[index];
        const FailSafePlace& place = places_[row];
        const CompiledOutput& output = table_->output(row);
        note_result(channel, status, result);
        table_->result(row, last_sent, result);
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
