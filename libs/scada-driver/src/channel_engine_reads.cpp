// READ_NOW (driver interface contract 8.14; decision D-183): an order that
// reads one point at the head of the channel's orders, and on a demoted
// device probes it. Review by a person: command handling.
//
// A READ_NOW sends only a planned request, or its split form, with neither
// `side_effect` nor `exclusive` set and outside every chain (the committee
// on 6b-3, B1 and B2): it changes nothing on the device and never
// publishes half a chain. It counts toward demotion but never touches the
// run of consecutive time-outs (7.3), and leaves the poll cycles alone.

#include "scada/common/large_allocator.h"
#include "scada/driver/channel_engine.h"

#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/scheduler.h"
#include "scada/driver/transport.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver {

namespace {

// At most one READ_NOW probe of a physical unit in this time (8.14).
constexpr std::int64_t PROBE_SPACING_NS = 10'000'000'000;

Answer rejected(Reason reason) noexcept {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

// A READ_NOW the device answered busy: REJECTED BUSY with the device's
// code (DI 8.8, R-4; #406).
Answer busy_answer(const DecodeResult& decoded) noexcept {
    return Answer{.status = SCADA_RESULT_REJECTED,
                  .reason = Reason::BUSY,
                  .raw = decoded.raw};
}

// The answer of a READ_NOW whose read was COMM_FAIL (8.14).
Answer no_response() noexcept {
    return Answer{.status = SCADA_RESULT_TIMEOUT,
                  .reason = Reason::NO_RESPONSE};
}

// True when devices `one` and `other` of a channel are one unit (3.4).
bool one_unit(const CompiledDevice& one, const CompiledDevice& other) noexcept {
    return &one == &other ||
           (one.unit != CompiledDevice::OWN_UNIT && one.unit == other.unit);
}

}  // namespace

void ChannelEngine::add_read_now(const EngineOrder& order) noexcept {
    const auto refuse = [this, &order](Reason reason) {
        if (host_->claim(order.ticket)) {
            host_->ended(
                OrderEnd{.ticket = order.ticket, .answer = rejected(reason)});
        }
    };
    if (order.device >= channel_->devices.size()) {
        refuse(Reason::NOT_SUPPORTED);
        return;
    }
    const CompiledDevice& device = channel_->devices[order.device];
    if (!device.enabled) {
        refuse(Reason::CONFIG_MISMATCH);  // a disabled device (8.8)
        return;
    }
    // B1, B2: a request that changes nothing and publishes no half chain.
    // Found once at the start (PR 219 S10).
    const LargeVector<std::uint32_t>& requests =
        devices_[order.device].read_now;
    const std::uint32_t request =
        order.point < requests.size() ? requests[order.point] : NO_REQUEST;
    if (request == NO_REQUEST ||
        device.points[order.point].access == Access::WO) {
        refuse(Reason::NOT_SUPPORTED);
        return;
    }
    // At most one READ_NOW of a point in flight (the committee on 6b-3:
    // steady READ_NOWs do not starve the polls).
    const bool queued = std::any_of(
        orders_.begin(), orders_.end(), [&order](const PendingOrder& pending) {
            return pending.order.read_now &&
                   pending.order.device == order.device &&
                   pending.order.point == order.point;
        });
    if (queued) {
        refuse(Reason::BUSY);
        return;
    }
    const OrderTicket ticket{.id = order.ticket,
                             .device = order.device,
                             .kind = OrderKind::READ_NOW,
                             .steps = 1};
    if (orders_.size() >= orders_.capacity() || !scheduler_.add_order(ticket)) {
        refuse(Reason::BUSY);
        return;
    }
    orders_.push_back(
        PendingOrder{.order = order, .steps = 1, .request = request});
}

bool ChannelEngine::probed_lately(std::uint32_t device,
                                  std::int64_t now_ns) const noexcept {
    const CompiledDevice& own = channel_->devices[device];
    for (std::size_t other = 0; other < channel_->devices.size(); ++other) {
        const std::optional<std::int64_t>& sent = devices_[other].read_probe_ns;
        if (sent.has_value() && one_unit(own, channel_->devices[other]) &&
            now_ns - *sent < PROBE_SPACING_NS) {
            return true;
        }
    }
    return false;
}

std::optional<std::uint32_t> ChannelEngine::split_form_of(
    std::uint32_t device, std::uint32_t request,
    std::uint32_t point) const noexcept {
    const ReadPlan& plan = channel_->devices[device].plan;
    for (const std::uint32_t form : plan.requests[request].split) {
        if (form >= plan.requests.size()) {
            continue;
        }
        const Request& split = plan.requests[form];
        if (!split.side_effect && !split.exclusive &&
            std::find(split.points.begin(), split.points.end(), point) !=
                split.points.end()) {
            return form;
        }
    }
    return std::nullopt;
}

void ChannelEngine::read_failed(std::uint32_t device, const Request& sent,
                                End end, bool probe,
                                std::int64_t now_ns) noexcept {
    DeviceRun& run = devices_[device];
    if (end == End::BROKEN) {
        ++counts_.broken;
        ++run.diag.errors;
    } else {
        ++counts_.timeouts;
        if (end == End::TIMEOUT) {
            ++run.diag.timeouts;
        }
    }
    after_bad_frame(sent, end);
    if (!probe) {
        // Toward demotion, never the run of time-outs (the committee on
        // 6b-3). A failed probe counts nothing: an operator's READ_NOW
        // never pushes the automatic recovery out (R-12; PR 219 S1).
        (void)failures_.request_ended(device, RequestEnd::FAILED, now_ns);
    }
}

std::uint32_t ChannelEngine::request_as_now(std::uint32_t device,
                                            std::uint32_t request,
                                            std::uint32_t point,
                                            bool& send) const noexcept {
    // A plain index and a flag, not an optional: GCC's release build
    // misreads the optional's value as uninitialized.
    send = !scheduler_.absent_now(device, request);
    if (!send || !scheduler_.split_now(device, request)) {
        return request;
    }
    const std::optional<std::uint32_t> form =
        split_form_of(device, request, point);
    // No split form, or its split form was refused too.
    send = form.has_value() && !scheduler_.absent_now(device, *form);
    return form.value_or(request);
}

void ChannelEngine::identity_after_probe(std::uint32_t device,
                                         std::int64_t now_ns) noexcept {
    // The mode first: a device entering IDENTITY has its next cycle set by
    // `set_mode`, which would undo the cycle asked for below.
    sync_scheduler();
    if (!scheduler_.identity_running(device)) {
        scheduler_.identity_again(device, now_ns,
                                  Scheduler::IdentityFloor::FASTEST_PERIOD);
    }
}

ChannelEngine::ReadEnd ChannelEngine::read_once(
    std::uint32_t device, std::uint32_t request, bool probe,
    std::int64_t expiry_ns) noexcept {
    const std::int64_t start = clock_->monotonic_ns();
    const Choice choice{
        .kind = probe ? Choice::Kind::PROBE : Choice::Kind::ORDER,
        .device = device,
        .request = request,
        .timeout_ns = std::max<std::int64_t>(expiry_ns - start, 1)};
    DecodeResult decoded;
    End end = attempt(choice, decoded);
    const std::int64_t now = clock_->monotonic_ns();
    const Request& sent = channel_->devices[device].plan.requests[request];
    const bool left = attempt_sent_;
    switch (end) {
        case End::NOT_SENT:
            return ReadEnd{.answer = rejected(Reason::NOT_SUPPORTED)};
        case End::CLOSED:
            lose(now);  // every device of the channel (7.3)
            if (!left) {
                // Nothing left: the send failed or the peer had closed.
                return ReadEnd{.answer = rejected(Reason::COMM_FAIL)};
            }
            return ReadEnd{.answer = no_response(), .sent = true};
        case End::ABANDONED:
            // A stop gave up the read (DI 10).
            return ReadEnd{.answer = no_response(), .sent = true};
        case End::PARTIAL:
            if (channel_->transport != TransportKind::SERIAL) {
                close_own(now, false, CloseReason::PARTIAL);
                return ReadEnd{.answer = no_response(), .sent = true};
            }
            end = End::TIMEOUT;  // as a time-out on a line (7.2)
            break;
        case End::ANSWER:
        case End::TIMEOUT:
        case End::BROKEN:
        case End::UNREACHABLE:
            break;
    }
    if (end != End::ANSWER) {
        read_failed(device, sent, end, probe, now);
        Answer answer = no_response();
        if (end == End::UNREACHABLE) {
            answer.raw = decoded.raw;  // the gateway's code (DI 8.8, R-4)
        }
        return ReadEnd{.answer = answer, .sent = true};
    }
    return read_answered(device, request, probe, decoded, now);
}

ChannelEngine::ReadEnd ChannelEngine::read_answered(
    std::uint32_t device, std::uint32_t request, bool probe,
    const DecodeResult& decoded, std::int64_t now_ns) noexcept {
    using Kind = DecodeResult::Kind;
    if (probe) {
        // Alive, busy or not; a refusal of service keeps a refusing device
        // refusing (D-278). An operator's READ_NOW as a probe neither adds
        // to the run nor empties it, whatever is eligible (7.3; D-375: an
        // answer empties the run only where a time-out would add to it).
        failures_.probe_ended(device, true, now_ns, refuses_service(decoded));
        scheduler_.clear_failing(device);  // it answered (D-283)
        if (failures_.identity_pending(device)) {
            // Recovered with its identity to check: a swapped device's
            // value is never published GOOD (D-147; PR 219 B1).
            identity_after_probe(device, now_ns);
            return ReadEnd{.answer = decoded.kind == Kind::BUSY
                                         ? busy_answer(decoded)
                                         : Answer{},
                           .sent = true};
        }
    }
    if (decoded.kind == Kind::BUSY) {
        if (!probe) {
            (void)failures_.request_ended(device, RequestEnd::NOT_COUNTED,
                                          now_ns);
        }
        return ReadEnd{.answer = busy_answer(decoded), .sent = true};
    }
    if (!probe) {
        (void)failures_.request_ended(device, RequestEnd::ANSWERED, now_ns);
    }
    const bool refused = decoded.kind == Kind::SPLIT;
    if (refused && scheduler_.refused_by_read(device, request)) {
        // Its split form follows (6.3): no retry (Q2).
        return ReadEnd{.sent = true, .split = true};
    }
    const Request& sent = channel_->devices[device].plan.requests[request];
    if (refused || decoded.kind == Kind::ABSENT) {
        // Not on this device: its points are ABSENT (5.2, 6.3).
        sink_count_ = 0;
        for (const std::uint32_t point : sent.points) {
            if (sink_count_ < sink_storage_.size()) {
                sink_storage_[sink_count_++] = DeliveredSample{
                    .point = point,
                    .sample = RawSample{.outcome = Outcome::ABSENT}};
            }
        }
    }
    // Every point the request read, as a poll's (the tag says which).
    process(device, std::span(sink_storage_).first(sink_count_));
    return ReadEnd{.sent = true};
}

void ChannelEngine::run_read_now(std::size_t index) noexcept {
    const PendingOrder pending = orders_[index];
    const EngineOrder& order = pending.order;
    const std::uint32_t device = order.device;
    const std::int64_t now = clock_->monotonic_ns();
    // The gate at execution (the committee on 6b-3): RUNNING with the
    // epoch check 8 read is a read, DEMOTED or REFUSING with it a probe;
    // anything else
    // is refused with nothing sent.
    const bool moved = host_->epoch(device) != order.epoch;
    const DeviceStatus state = failures_.state(device);
    // A refusing device is probed as a demoted one is (D-278).
    const bool probe =
        (state == DeviceStatus::DEMOTED || state == DeviceStatus::REFUSING) &&
        !moved;
    if (!probe) {
        if (const std::optional<Answer> refused =
                refuse_at_execution(state, moved)) {
            refuse_order(index, *refused);
            return;
        }
    } else if (probed_lately(device, now)) {
        refuse_order(index, rejected(Reason::BUSY));  // one per 10 s
        return;
    }
    if (now >= order.expiry_ns) {
        refuse_order(index, Answer{.status = SCADA_RESULT_EXPIRED,
                                   .reason = Reason::EXPIRED_BEFORE_SEND});
        return;
    }
    if (transport_->closed_by_peer()) {
        // Nothing leaves (7.3): not connected is COMM_FAIL.
        refuse_order(index, rejected(Reason::COMM_FAIL));
        lose(now);
        return;
    }
    // The request as the device takes it now (6.3).
    bool send = false;
    const std::uint32_t request =
        request_as_now(device, pending.request, order.point, send);
    if (!host_->claim(order.ticket)) {
        // The stop took it first: nothing is sent, nothing posted.
        (void)scheduler_.not_sent();
        orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(index));
        return;
    }
    // Out of the queue before any I/O: a close in the exchange ends the
    // orders in progress, and this one is ended here.
    OrderEnd end = take_order(index, Answer{});
    if (!send) {
        // ABSENT already, its tag says so: nothing is sent.
        (void)scheduler_.not_sent();
        host_->ended(end);
        return;
    }
    if (probe) {
        devices_[device].read_probe_ns = now;
    }
    ReadEnd read = read_once(device, request, probe, order.expiry_ns);
    // Sent only once a byte left (PR 219 S5).
    end.sent = read.sent;
    end.first_sent_ns = read.sent ? now : 0;
    end.last_sent_ns = end.first_sent_ns;
    if (read.split) {
        const std::optional<std::uint32_t> form =
            split_form_of(device, pending.request, order.point);
        const std::int64_t form_ns = clock_->monotonic_ns();
        if (!form.has_value() || form_ns >= order.expiry_ns) {
            // No form reads it: ABSENT (6.3). Or the expiry passed: nothing
            // more is sent (8.7), and since the device answered, the
            // READ_NOW is OK with nothing published; the request is split,
            // so the next poll reads the point by its form.
            read.answer = Answer{};
        } else {
            // The probe ended with the refusal: the split form is a read
            // of the recovered device, not a second probe.
            read = read_once(device, *form, false, order.expiry_ns);
            end.last_sent_ns = read.sent ? form_ns : end.last_sent_ns;
            read.answer = read.split ? Answer{} : read.answer;  // ABSENT
        }
    }
    end.answer = read.answer;
    publish_states();
    host_->ended(end);
}

}  // namespace scada::driver
