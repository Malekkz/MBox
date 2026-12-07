// What follows a write (driver interface contract 8.10; decision D-183):
// the tag of a write-only target, and the read-back of the output's
// feedback. Review by a person: command handling.
//
// After an OK, PARTIAL or TIMEOUT write of which something was sent, the
// feedback on this channel is read `settle` after the write's end, its
// answer or its deadline (the committee on 6b-3, Q3, Q4), so that it is
// fresh when `scada-cmd` compares it. A read-back is a read: it obeys the
// pacing of every request and not the write interval, and it never runs
// between the steps of a list (the lead's ruling Q-a). It has a table of
// its own and never meets the worker's orders, claims or host (B3). It is
// dropped at a lost or closed connection, whose reconnect polls afresh
// (Q-d), at the stop, and when its device's epoch moved. It sends only a
// request READ_NOW may send (B1, B2), once (Q2). A pulse gets no second
// read-back after its duration: the protocol owns the pulse (Q-b).
//
// OK means only that the device accepted the write (8.10). A `wo` point is
// never polled, so its tag shows the value last written, UNCERTAIN and
// LOCAL_TIME: written, not confirmed. It is never GOOD, and never confirms
// the driver's own write (the committee on 6b-3, Q5).

#include "scada/common/large_allocator.h"
#include "scada/driver/channel_engine.h"

#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/scheduler.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <vector>

namespace scada::driver {

namespace {

constexpr std::int64_t NEVER_NS = std::numeric_limits<std::int64_t>::max();

// `time` + `interval`, saturated at NEVER_NS.
std::int64_t later(std::int64_t time, std::int64_t interval) noexcept {
    if (interval <= 0) {
        return time;
    }
    return time > NEVER_NS - interval ? NEVER_NS : time + interval;
}

// True for the results after which the feedback is read back (8.10): OK,
// PARTIAL and TIMEOUT.
bool read_back_after(const Answer& answer) noexcept {
    return answer.status == SCADA_RESULT_OK ||
           answer.status == SCADA_RESULT_TIMEOUT ||
           (answer.status == SCADA_RESULT_DEVICE_ERROR &&
            answer.reason == Reason::PARTIAL);
}

}  // namespace

void ChannelEngine::set_up_read_backs() {
    std::size_t count = 0;
    read_back_base_.reserve(channel_->devices.size());
    for (const CompiledDevice& device : channel_->devices) {
        read_back_base_.push_back(count);
        count += 2 * device.outputs.size();
    }
    read_backs_.resize(count);
}

void ChannelEngine::drop_read_back(std::size_t index) noexcept {
    ReadBack& entry = read_backs_[index];
    if (entry.handed) {
        // Its ticket leaves the scheduler too: a dropped ticket left queued
        // would let a second read-back take the one place kept for it, and
        // a write the queue admits would be refused BUSY (the re-check of
        // PR 225).
        (void)scheduler_.remove_order(READ_BACK_TICKET | index);
    }
    entry.armed = false;
    entry.handed = false;
}

void ChannelEngine::drop_read_backs() noexcept {
    for (std::size_t index = 0; index < read_backs_.size(); ++index) {
        drop_read_back(index);
    }
}

void ChannelEngine::written_end(const EngineOrder& order, const Answer& answer,
                                bool sent, std::int64_t end_ns) noexcept {
    if (order.device >= channel_->devices.size()) {
        return;
    }
    const CompiledDevice& device = channel_->devices[order.device];
    if (order.output >= device.outputs.size()) {
        return;
    }
    const CompiledOutput& output = device.outputs[order.output];
    if (sent && connected_ && read_back_after(answer)) {
        // A newer write of the output replaces its read-backs.
        const std::uint32_t source =
            output.feedback_device.value_or(order.device);
        const std::size_t base =
            read_back_base_[order.device] + (2 * std::size_t{order.output});
        for (std::size_t index = 0; index < 2; ++index) {
            drop_read_back(base + index);
            ReadBack& entry = read_backs_[base + index];
            if (index >= output.feedback_count ||
                source >= channel_->devices.size() ||
                !channel_->devices[source].enabled) {
                continue;
            }
            const std::uint32_t point =
                *std::next(output.feedback_points.begin(),
                           static_cast<std::ptrdiff_t>(index));
            // The request a READ_NOW of the point sends, found at the start
            // (PR 219 S10).
            const LargeVector<std::uint32_t>& requests =
                devices_[source].read_now;
            const std::uint32_t request =
                point < requests.size() ? requests[point] : NO_REQUEST;
            if (request == NO_REQUEST) {
                continue;  // none that changes nothing (B1, B2): no read-back
            }
            entry = ReadBack{.due_ns = later(end_ns, output.settle_ns),
                             .epoch = failures_.epoch(source),
                             .device = source,
                             .point = point,
                             .request = request,
                             .armed = true};
        }
    }
    if (answer.status != SCADA_RESULT_OK) {
        return;
    }
    const std::uint32_t point = output.point;
    if (point >= device.points.size() ||
        device.points[point].access != Access::WO ||
        !device.points[point].rules.has_tag) {
        return;
    }
    // The source time is the time of the OK (8.10), set by the owner.
    processed_ = ProcessedSample{
        .write_tag = true,
        .tag = TagWrite{.value = order.written,
                        .quality = tag::Quality::UNCERTAIN,
                        .flags = SCADA_FLAG_LOCAL_TIME,
                        .source_time_ns = clock_->realtime_ns()}};
    tags_->write_point(order.device, point, processed_);
}

std::int64_t ChannelEngine::hand_read_back(std::int64_t now_ns) noexcept {
    const bool waiting =
        std::any_of(read_backs_.begin(), read_backs_.end(),
                    [](const ReadBack& entry) { return entry.handed; });
    if (waiting || !orders_.empty()) {
        // One at a time, never into a list (Q-a): the step after the
        // order or the read-back looks again.
        return NEVER;
    }
    std::optional<std::size_t> first;
    for (std::size_t index = 0; index < read_backs_.size(); ++index) {
        if (read_backs_[index].armed &&
            (!first ||
             read_backs_[index].due_ns < read_backs_[*first].due_ns)) {
            first = index;
        }
    }
    if (!first) {
        return NEVER;
    }
    ReadBack& entry = read_backs_[*first];
    if (entry.due_ns > now_ns) {
        return entry.due_ns;
    }
    const OrderTicket ticket{.id = READ_BACK_TICKET | *first,
                             .device = entry.device,
                             .kind = OrderKind::READ_NOW,
                             .steps = 1};
    entry.handed = scheduler_.add_order(ticket);
    if (!entry.handed) {
        // Refused (a device the scheduler does not serve): dropped, so the
        // step never comes back to it at once (the review of PR 225: the
        // worker spun). The next step looks at the others.
        entry.armed = false;
        return now_ns;
    }
    return NEVER;
}

void ChannelEngine::run_read_back(std::uint64_t ticket) noexcept {
    const std::uint64_t slot = ticket & ~READ_BACK_TICKET;
    if (slot >= read_backs_.size() || !read_backs_[slot].handed) {
        (void)scheduler_.not_sent();  // dropped since it was handed
        return;
    }
    const ReadBack entry = read_backs_[slot];
    read_backs_[slot].armed = false;
    read_backs_[slot].handed = false;
    const std::uint32_t device = entry.device;
    // The gate (the committee on 6b-3): RUNNING with the epoch it was armed
    // in; a demoted device is not probed by a read-back.
    if (failures_.state(device) != DeviceStatus::RUNNING ||
        failures_.epoch(device) != entry.epoch) {
        (void)scheduler_.not_sent();
        return;
    }
    if (transport_->closed_by_peer()) {
        (void)scheduler_.not_sent();
        lose(clock_->monotonic_ns());  // nothing leaves (7.3)
        return;
    }
    bool send = false;
    const std::uint32_t request =
        request_as_now(device, entry.request, entry.point, send);
    if (!send) {
        (void)scheduler_.not_sent();  // ABSENT already, its tag says so
        return;
    }
    // A read-back has no expiry: the device's time-out bounds its wait.
    const ReadEnd read = read_once(device, request, false, NEVER);
    if (read.split) {
        const std::optional<std::uint32_t> form =
            split_form_of(device, entry.request, entry.point);
        if (form.has_value()) {
            (void)read_once(device, *form, false, NEVER);
        }
    }
    publish_states();
}

}  // namespace scada::driver
