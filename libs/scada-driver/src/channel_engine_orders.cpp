// The order path of the channel engine (driver interface contract 6.6, 7.3,
// 8.3 to 8.9; decision D-180). Review by a person: command handling.
//
// An order is an output's list of writes, sent in order as an exclusive
// sequence. At its first step, in this order and with nothing that waits in
// between: the device's state and epoch (refuse_at_execution), the peer's
// close, an AUTO order's check 6 (check 11, R-21), the expiry (check 11), the
// encode, the host's claim, the clock, the send. A later step checks the expiry
// and encodes again. Each step is sent once and never retried (8.9); its
// deadline is the device's `write_timeout` plus `write_timeout_per_value` per
// unit, and never later than the expiry (8.7). judge_step gives the verdict of
// each step.

#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/scheduler.h"
#include "scada/driver/timing.h"
#include "scada/driver/transport.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace scada::driver {

namespace {

// The span of one write step (D-181): the transport's stop wake is off and
// a close is abortive, from before its first byte until the step's end.
class WriteSpan {
public:
    explicit WriteSpan(Transport& transport) noexcept
        : transport_(&transport), wake_(transport.wake()) {
        transport_->set_wake(-1);
        transport_->abort_on_close(true);
    }
    ~WriteSpan() {
        transport_->abort_on_close(false);
        transport_->set_wake(wake_);
    }
    WriteSpan(const WriteSpan&) = delete;
    WriteSpan& operator=(const WriteSpan&) = delete;
    WriteSpan(WriteSpan&&) = delete;
    WriteSpan& operator=(WriteSpan&&) = delete;

private:
    Transport* transport_;
    int wake_;
};

constexpr std::size_t NOT_FOUND = std::numeric_limits<std::size_t>::max();
constexpr std::int64_t NEVER_NS = std::numeric_limits<std::int64_t>::max();

std::int64_t later(std::int64_t time, std::int64_t interval) noexcept {
    if (interval <= 0) {
        return time;
    }
    return time > NEVER_NS - interval ? NEVER_NS : time + interval;
}

Framing framing_for(TransportKind transport) noexcept {
    switch (transport) {
        case TransportKind::TCP:
            return Framing::STREAM;
        case TransportKind::RTU_OVER_TCP:
            return Framing::SERIAL_OVER_STREAM;
        case TransportKind::SERIAL:
            break;
    }
    return Framing::SERIAL;
}

// The reason of an own close after a write step that left the stream
// unclean (7.3): a technician reads a silent device and a cut frame as
// different faults (#403).
CloseReason write_close_reason(StepEnd end) noexcept {
    switch (end) {
        case StepEnd::NO_ANSWER:
            return CloseReason::WRITE_TIMEOUT;
        case StepEnd::BROKEN:
            return CloseReason::BROKEN;
        case StepEnd::SEND_PARTIAL:
        case StepEnd::ANSWERED:
        case StepEnd::SEND_FAILED:
        case StepEnd::CLOSED:
        case StepEnd::EXPIRED:
        case StepEnd::NOT_ENCODED:
        case StepEnd::RECONNECT:
        case StepEnd::CLAIM_LOST:
            break;
    }
    return CloseReason::PARTIAL;  // a send cut off mid-frame
}

}  // namespace

void ChannelEngine::build_writes() noexcept {
    writes_.clear();
    writes_.reserve(channel_->devices.size());
    for (const CompiledDevice& device : channel_->devices) {
        auto& outputs = writes_.emplace_back();
        outputs.reserve(device.outputs.size());
        for (const CompiledOutput& output : device.outputs) {
            OutputWrites& built = outputs.emplace_back();
            // In OrderList order.
            const std::array<std::pair<const WriteList*, std::vector<Request>*>,
                             3>
                lists{{{&output.value, &std::get<0>(built.lists)},
                       {&output.on, &std::get<1>(built.lists)},
                       {&output.off, &std::get<2>(built.lists)}}};
            for (const auto& [steps, requests] : lists) {
                const std::size_t size =
                    std::min<std::size_t>(steps->size, WRITE_STEPS_MAX);
                requests->reserve(size);
                const auto used = std::span(steps->steps).first(size);
                for (const WriteStep& step : used) {
                    Request& request = requests->emplace_back();
                    request.kind = Request::Kind::WRITE;
                    request.space = step.space;
                    request.unit_id = step.unit_id;
                    request.first = step.first;
                    request.count = step.count;
                    request.points = {output.point};
                }
            }
        }
    }
}

const WriteList* ChannelEngine::list_of(
    const EngineOrder& order) const noexcept {
    if (order.device >= channel_->devices.size()) {
        return nullptr;
    }
    const CompiledDevice& device = channel_->devices[order.device];
    if (order.output >= device.outputs.size()) {
        return nullptr;
    }
    const CompiledOutput& output = device.outputs[order.output];
    switch (order.list) {
        case OrderList::VALUE:
            return &output.value;
        case OrderList::ON:
            return &output.on;
        case OrderList::OFF:
            return &output.off;
    }
    return nullptr;
}

std::size_t ChannelEngine::find_order(std::uint64_t ticket) const noexcept {
    for (std::size_t index = 0; index < orders_.size(); ++index) {
        if (orders_[index].order.ticket == ticket) {
            return index;
        }
    }
    return NOT_FOUND;
}

void ChannelEngine::add_order(const EngineOrder& order) noexcept {
    if (host_ == nullptr) {
        return;  // no host: nothing can be ended (a misuse)
    }
    if (order.read_now) {
        add_read_now(order);  // channel_engine_reads.cpp
        return;
    }
    const WriteList* list = list_of(order);
    const auto refuse = [this, &order](Reason reason) {
        if (host_->claim(order.ticket)) {
            host_->ended(OrderEnd{
                .ticket = order.ticket,
                .answer =
                    Answer{.status = SCADA_RESULT_REJECTED, .reason = reason}});
        }
    };
    if (list == nullptr || list->size == 0 || list->size > WRITE_STEPS_MAX) {
        refuse(Reason::NOT_SUPPORTED);
        return;
    }
    if (!channel_->devices[order.device].enabled) {
        refuse(Reason::CONFIG_MISMATCH);  // a disabled device (8.8)
        return;
    }
    const OrderTicket ticket{
        .id = order.ticket,
        .device = order.device,
        .kind = list->size > 1 ? OrderKind::WRITE_LIST : OrderKind::WRITE,
        .steps = list->size,
        .exclusive = list->size > 1,
        .feedback_device = channel_->devices[order.device]
                               .outputs[order.output]
                               .feedback_device};
    // 2.4: the command thread admits no more than the queue holds; a full
    // one is its rule broken, answered BUSY.
    if (orders_.size() >= orders_.capacity() || !scheduler_.add_order(ticket)) {
        refuse(Reason::BUSY);
        return;
    }
    orders_.push_back(PendingOrder{.order = order, .steps = list->size});
}

OrderEnd ChannelEngine::take_order(std::size_t index,
                                   const Answer& answer) noexcept {
    const PendingOrder pending = orders_[index];
    orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(index));
    return OrderEnd{.ticket = pending.order.ticket,
                    .answer = answer,
                    .first_sent_ns = pending.first_sent_ns,
                    .last_sent_ns = pending.last_sent_ns,
                    .sent = pending.sent};
}

void ChannelEngine::finish_order(std::size_t index,
                                 const Answer& answer) noexcept {
    host_->ended(take_order(index, answer));
}

void ChannelEngine::refuse_order(std::size_t index,
                                 const Answer& answer) noexcept {
    // Not one byte: the pacing is as before it, and it ends here.
    (void)scheduler_.not_sent();
    if (host_->claim(orders_[index].order.ticket)) {
        finish_order(index, answer);
        return;
    }
    // The stop took it: nothing is posted.
    orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(index));
}

bool ChannelEngine::count_write_end(std::uint32_t device, StepEnd end,
                                    const DecodeResult& decoded,
                                    std::int64_t now_ns) noexcept {
    switch (end) {
        case StepEnd::ANSWERED: {
            // A valid answer (7.3): it proves the connection, empties the
            // run of time-outs and resets the back-off. A gateway's "cannot
            // reach" and a broken content count toward demotion (7.4).
            count_answer(devices_[device], decoded);
            answered_since_connect_ = true;
            backoff_ns_ = channel_->connection.reconnect_min_ns;
            failures_.answer_seen();
            RequestEnd counted = RequestEnd::ANSWERED;
            if (decoded.kind == DecodeResult::Kind::BUSY) {
                counted = RequestEnd::NOT_COUNTED;
            } else if (decoded.kind == DecodeResult::Kind::UNREACHABLE ||
                       decoded.kind == DecodeResult::Kind::TARGET_SILENT) {
                counted = RequestEnd::FAILED;
            }
            (void)failures_.request_ended(device, counted, now_ns);
            return false;
        }
        case StepEnd::BROKEN:
            (void)failures_.request_ended(device, RequestEnd::FAILED, now_ns);
            return false;
        case StepEnd::NO_ANSWER:
        case StepEnd::SEND_PARTIAL:
            // A time-out counts toward demotion and adds to the run (7.3,
            // 7.4), as a read's does.
            return failures_.read_timed_out(device, now_ns).lost;
        case StepEnd::SEND_FAILED:
        case StepEnd::CLOSED:
        case StepEnd::EXPIRED:
        case StepEnd::NOT_ENCODED:
        case StepEnd::RECONNECT:
        case StepEnd::CLAIM_LOST:
            return false;
    }
    return false;
}

void ChannelEngine::after_write(StepEnd end, bool lost,
                                std::int64_t now_ns) noexcept {
    switch (end) {
        case StepEnd::SEND_FAILED:
        case StepEnd::CLOSED:
            lose(now_ns);
            return;
        case StepEnd::NO_ANSWER:
        case StepEnd::SEND_PARTIAL:
        case StepEnd::BROKEN:
            if (channel_->transport == TransportKind::SERIAL) {
                // The read rule (7.2): discard input and keep the quiet
                // time, so that a late answer is not the next one's.
                (void)transport_->discard_input();
                discard_before_send_ = true;
                quiet_until_ns_ = later(now_ns, quiet_time_ns(channel_->line));
                return;
            }
            // A write that may still arrive is never left on a stream,
            // `tcp` and `rtu_over_tcp` alike (7.3).
            if (lost) {
                close_own(now_ns, true, CloseReason::TIMEOUTS);
            } else {
                close_own(now_ns, false, write_close_reason(end));
            }
            return;
        case StepEnd::ANSWERED:
        case StepEnd::EXPIRED:
        case StepEnd::NOT_ENCODED:
        case StepEnd::RECONNECT:
        case StepEnd::CLAIM_LOST:
            return;
    }
}

void ChannelEngine::run_order(const Choice& choice) noexcept {
    // One rule for every order step, a read-back's too (the review of PR
    // 225).
    drop_order_chains(choice);
    if ((choice.order & READ_BACK_TICKET) != 0) {
        run_read_back(choice.order);  // channel_engine_readback.cpp
        return;
    }
    const std::size_t index = find_order(choice.order);
    if (index == NOT_FOUND || host_ == nullptr) {
        (void)scheduler_.not_sent();  // not ours: nothing to send
        return;
    }
    if (orders_[index].order.read_now) {
        run_read_now(index);  // channel_engine_reads.cpp
        return;
    }
    PendingOrder& pending = orders_[index];
    const std::uint32_t step = choice.step;
    const std::uint32_t device = pending.order.device;
    if (step == 0) {
        const bool moved = host_->epoch(device) != pending.order.epoch;
        if (const auto refused =
                refuse_at_execution(failures_.state(device), moved)) {
            refuse_order(index, *refused);
            return;
        }
        if (transport_->closed_by_peer()) {
            // Checked before a write (7.3): nothing of it leaves. The close
            // comes before the result.
            (void)scheduler_.not_sent();
            if (host_->claim(pending.order.ticket)) {
                const OrderEnd ended = take_order(
                    index, judge_step(0, pending.steps, StepEnd::SEND_FAILED,
                                      DecodeResult{})
                               .answer);
                lose(clock_->monotonic_ns());
                host_->ended(ended);
            } else {
                orders_.erase(orders_.begin() +
                              static_cast<std::ptrdiff_t>(index));
                lose(clock_->monotonic_ns());
            }
            return;
        }
        // Check 6 again for an AUTO order, right before its first byte and
        // never between the steps of a list (8.2 check 11, R-21): local
        // control taken while it was queued wins, and nothing is sent.
        if (pending.order.auto_source &&
            !host_->auto_allowed(device, pending.order.output)) {
            refuse_order(index, Answer{.status = SCADA_RESULT_NOT_AUTHORISED,
                                       .reason = Reason::LOCAL_AUTHORITY});
            return;
        }
    }
    DecodeResult decoded;
    const StepEnd end = send_step(pending, step, decoded);
    if (end == StepEnd::CLAIM_LOST) {
        // The stop took it at its claim: not sent, not ended.
        (void)scheduler_.not_sent();
        orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(index));
        return;
    }
    const StepVerdict verdict = judge_step(step, pending.steps, end, decoded);
    const std::int64_t now = clock_->monotonic_ns();
    const bool unsent = end == StepEnd::EXPIRED || end == StepEnd::NOT_ENCODED;
    if (unsent && !pending.sent && !pending.claimed) {
        refuse_order(index, verdict.answer);  // claimed, then ended
        return;
    }
    const bool lost = count_write_end(device, end, decoded, now);
    if (verdict.next) {
        after_write(end, lost, now);
        return;
    }
    if (unsent) {
        (void)scheduler_.not_sent();  // this step: not one byte
    } else if (step + 1 < pending.steps) {
        scheduler_.abort_order(device);  // the rest is not sent (8.5)
    }
    // The connection first, then the result (7.3): a requester that reads
    // the result finds the write's connection already closed.
    const EngineOrder order = pending.order;
    const OrderEnd ended = take_order(index, verdict.answer);
    after_write(end, lost, now);
    written_end(order, verdict.answer, ended.sent, now);
    host_->ended(ended);
}

StepEnd ChannelEngine::send_step(PendingOrder& pending, std::uint32_t step,
                                 DecodeResult& decoded) noexcept {
    const EngineOrder& order = pending.order;
    const CompiledDevice& device = channel_->devices[order.device];
    DeviceRun& run = devices_[order.device];
    const WriteList& list = *list_of(order);
    const WriteStep& write = *std::next(list.steps.begin(), step);
    const auto& lists = writes_[order.device][order.output].lists;
    const Request& request = (*std::next(
        lists.begin(), static_cast<std::ptrdiff_t>(order.list) - 1))[step];
    if (clock_->monotonic_ns() >= order.expiry_ns) {
        return StepEnd::EXPIRED;  // check 11, and before each later step
    }
    const bool fixed = write.carries == WriteStep::Carries::FIXED;
    Attempt sent{.framing = framing_for(channel_->transport),
                 .write_pattern = fixed ? write.pattern : order.pattern,
                 .write_width = fixed ? write.width : order.width};
    TxBuffer out{.bytes = std::span(tx_).first(run.max_frame)};
    const EncodeResult encoded =
        protocol_->encode(device, channel_state_, request, sent, out);
    if (encoded.kind != EncodeResult::Kind::OK ||
        encoded.length > out.bytes.size()) {
        return StepEnd::NOT_ENCODED;
    }
    discard_before_send_ = false;
    if (step == 0) {
        if (!host_->claim(order.ticket)) {
            return StepEnd::CLAIM_LOST;  // the stop took it first
        }
        pending.claimed = true;
    }
    // One clock reading for the expiry and the send (8.7, the committee's
    // ruling): a step whose last byte would leave at or after the expiry is
    // not started.
    const std::int64_t sent_ns = clock_->monotonic_ns();
    if (later(sent_ns, frame_time_ns(channel_->line, encoded.length)) >=
        order.expiry_ns) {
        return StepEnd::EXPIRED;
    }
    // From the first byte to the answer or the deadline: no stop wake
    // abandons the step, and a close in between is abortive (DI 10; the
    // committee's MUST 2 and 6; D-181).
    // A guard: an order is never a kept engine's first send, its devices
    // INITIALISING until a read answers, which the engine refuses (D-229).
    drain_kept();
    const WriteSpan span(*transport_);
    exchange_open_ = true;  // until its whole answer is read (D-226)
    const IoStatus status =
        transport_->send(std::span(tx_).first(encoded.length));
    ++counts_.requests;
    ++run.diag.requests;
    request_rate_.add(sent_ns);
    if (status == IoStatus::PARTIAL || status == IoStatus::OK) {
        if (step == 0) {
            pending.sent = true;
            pending.first_sent_ns = sent_ns;
        }
        pending.last_sent_ns = sent_ns;
    }
    if (status == IoStatus::PARTIAL) {
        return StepEnd::SEND_PARTIAL;
    }
    if (status != IoStatus::OK) {
        return StepEnd::SEND_FAILED;
    }
    // The deadline: `write_timeout` plus its per-unit part, the frame times
    // and the margin, and as a whole never past the expiry (8.7).
    std::size_t have = 0;
    std::size_t frame_bytes = 0;
    const End end = wait_answer(order.device, request, sent, encoded.length,
                                encoded.expected_max,
                                write_timeout_ns(device.failure, request.count),
                                have, frame_bytes, order.expiry_ns);
    switch (end) {
        case End::ANSWER:
            break;
        case End::TIMEOUT:
        case End::ABANDONED:
            ++counts_.timeouts;
            ++run.diag.timeouts;
            return StepEnd::NO_ANSWER;
        case End::BROKEN:
            ++counts_.broken;
            ++run.diag.errors;
            return StepEnd::BROKEN;
        case End::CLOSED:
            return StepEnd::CLOSED;
        case End::PARTIAL:
        case End::NOT_SENT:
        case End::UNREACHABLE:
            return StepEnd::BROKEN;
    }
    run.response.add(first_byte_ns_ - sent_ns);
    if (channel_->transport == TransportKind::SERIAL) {
        quiet_until_ns_ =
            later(clock_->monotonic_ns(), inter_frame_gap_ns(channel_->line));
    }
    SampleSink sink(sink_storage_);
    decoded = protocol_->decode(device, run.protocol, request, sent,
                                std::span(rx_).first(frame_bytes), sink);
    if (decoded.kind == DecodeResult::Kind::ECHO_MISMATCH) {
        // Its record, then exactly a broken answer: TIMEOUT NO_RESPONSE, an
        // abortive close, counted, never sent again (DI 0.20, D-285).
        note_echo_mismatch(order.device, run.protocol.echo);
        decoded.kind = DecodeResult::Kind::BROKEN;
    }
    if (have > frame_bytes && channel_->transport != TransportKind::SERIAL) {
        std::copy(rx_.begin() + static_cast<std::ptrdiff_t>(frame_bytes),
                  rx_.begin() + static_cast<std::ptrdiff_t>(have), rx_.begin());
        carry_ = have - frame_bytes;
    } else if (have > frame_bytes) {
        discard_before_send_ = true;
    }
    if (decoded.kind == DecodeResult::Kind::BROKEN) {
        ++counts_.broken;
        ++run.diag.errors;
        return StepEnd::BROKEN;
    }
    return StepEnd::ANSWERED;
}

bool ChannelEngine::order_in_progress() const noexcept {
    return std::any_of(
        orders_.begin(), orders_.end(),
        [](const PendingOrder& pending) { return pending.sent; });
}

void ChannelEngine::end_in_progress() noexcept {
    if (host_ == nullptr) {
        return;
    }
    for (std::size_t index = 0; index < orders_.size();) {
        const PendingOrder& pending = orders_[index];
        if (!pending.sent) {
            ++index;  // queued: it waits for the next connection (test 41)
            continue;
        }
        // In progress: its first step was sent, the rest is not (8.5).
        // `Scheduler::reconnect` ends it too, but after an own close only at
        // the next connect: until then the scheduler holds no order the
        // engine has ended (#402).
        scheduler_.abort_order(pending.order.device);
        finish_order(index, judge_step(1, pending.steps, StepEnd::RECONNECT,
                                       DecodeResult{})
                                .answer);
    }
}

void ChannelEngine::end_reconnected(std::size_t count) noexcept {
    const std::size_t ended = std::min(count, ended_.size());
    for (std::size_t slot = 0; slot < ended; ++slot) {
        const std::size_t index = find_order(ended_[slot]);
        if (index == NOT_FOUND || host_ == nullptr || !orders_[index].sent) {
            continue;  // ended at the close, or never started
        }
        finish_order(index, judge_step(1, orders_[index].steps,
                                       StepEnd::RECONNECT, DecodeResult{})
                                .answer);
    }
}

std::int64_t ChannelEngine::expire_unconnected(std::int64_t now_ns) noexcept {
    std::int64_t next = NEVER;
    if (connected_ || host_ == nullptr) {
        return next;
    }
    for (std::size_t index = 0; index < orders_.size();) {
        const PendingOrder& pending = orders_[index];
        if (pending.sent || now_ns < pending.order.expiry_ns) {
            // In progress orders end at the close (end_in_progress).
            if (!pending.sent) {
                next = std::min(next, pending.order.expiry_ns);
            }
            ++index;
            continue;
        }
        // Queued across a reconnect that did not come in time (conformance
        // test 41): nothing was sent.
        (void)scheduler_.remove_order(pending.order.ticket);
        const std::uint64_t ticket = pending.order.ticket;
        if (host_->claim(ticket)) {
            finish_order(index, Answer{.status = SCADA_RESULT_REJECTED,
                                       .reason = Reason::COMM_FAIL});
        } else {
            orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(index));
        }
    }
    return next;
}

}  // namespace scada::driver
