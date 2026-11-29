#include "command_link.h"

#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/failure.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include <fcntl.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace scada::driver::detail {

namespace {

// Makes the eventfd `descriptor` readable. A full counter (EAGAIN) is
// readable already; nothing else can fail for an eventfd we own.
void raise(int descriptor) noexcept {
    if (descriptor < 0) {
        return;
    }
    const std::uint64_t one = 1;
    if (::write(descriptor, &one, sizeof(one)) < 0) {
        return;  // EAGAIN: already readable
    }
}

// Reads the eventfd `descriptor` empty; nothing when it is not readable.
void clear(int descriptor) noexcept {
    if (descriptor < 0) {
        return;
    }
    std::uint64_t count = 0;
    if (::read(descriptor, &count, sizeof(count)) < 0) {
        return;  // EAGAIN: not readable
    }
}

}  // namespace

void DeviceView::publish(DeviceStatus state, std::uint64_t epoch) noexcept {
    const std::uint64_t word =
        (epoch << STATE_BITS) | static_cast<std::uint64_t>(state);
    // One writer, the worker: a plain load and store do.
    if (word_.load(std::memory_order_relaxed) != word) {
        word_.store(word, std::memory_order_release);
    }
}

void DeviceView::publish(DeviceStatus state) noexcept {
    const Seen now = seen();
    if (now.state != state) {
        publish(state, now.epoch + 1);
    }
}

OrderLink::OrderLink(std::size_t capacity, std::size_t devices)
    : orders_(capacity),
      outcomes_(capacity),
      cells_(capacity),
      views_(devices) {
    free_cells_.reserve(capacity);
    for (std::size_t cell = capacity; cell > 0; --cell) {
        free_cells_.push_back(static_cast<std::uint32_t>(cell - 1));
    }
}

Status OrderLink::open(int outcome_wake) noexcept {
    order_fd_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!order_fd_.valid()) {
        return {StatusCode::UNAVAILABLE, "no eventfd for a worker's orders"};
    }
    if (outcome_wake >= 0) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
        outcome_fd_ = Fd(::fcntl(outcome_wake, F_DUPFD_CLOEXEC, 0));
        if (!outcome_fd_.valid()) {
            return {StatusCode::UNAVAILABLE,
                    "no copy of the command thread's eventfd"};
        }
    }
    return {};
}

bool OrderLink::admit(Order& order) noexcept {
    if (in_flight() >= orders_.capacity() || free_cells_.empty()) {
        return false;
    }
    const std::uint32_t cell = free_cells_.back();
    std::atomic<std::uint64_t>& claim = cells_[cell];
    // Only the command thread moves a cell out of FREE, or back to it.
    const std::uint64_t sequence =
        (claim.load(std::memory_order_relaxed) >> CLAIM_BITS) + 1;
    order.cell = cell;
    order.sequence = sequence;
    // QUEUED before the order is in the ring, so that a worker that takes
    // it finds its cell ready (the ring's push releases the store).
    claim.store(word(sequence, Claim::QUEUED), std::memory_order_relaxed);
    if (!orders_.push(order)) {
        claim.store(word(sequence, Claim::FREE), std::memory_order_relaxed);
        return false;
    }
    free_cells_.pop_back();
    ++admitted_;
    raise(order_fd_.get());
    return true;
}

bool OrderLink::take_outcome(Outcome& out) noexcept {
    if (!outcomes_.pop(out)) {
        return false;
    }
    ++read_;
    if (out.cell < cells_.size()) {
        // The worker posts only for an order it claimed: the cell is the
        // order's, and nobody else moves it now.
        std::atomic<std::uint64_t>& claim = cells_[out.cell];
        const std::uint64_t sequence =
            claim.load(std::memory_order_acquire) >> CLAIM_BITS;
        claim.store(word(sequence, Claim::FREE), std::memory_order_relaxed);
        free_cells_.push_back(out.cell);
    }
    return true;
}

bool OrderLink::move(std::uint32_t cell, std::uint64_t sequence, Claim from,
                     Claim into) noexcept {
    if (cell >= cells_.size()) {
        return false;
    }
    std::uint64_t expected = word(sequence, from);
    // acq_rel on success: the winner sees what the order's admit wrote and
    // publishes its claim; acquire on failure (the committee's Q3).
    return cells_[cell].compare_exchange_strong(expected, word(sequence, into),
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire);
}

bool OrderLink::stop_claim(std::uint32_t cell,
                           std::uint64_t sequence) noexcept {
    return move(cell, sequence, Claim::QUEUED, Claim::STOPPED);
}

bool OrderLink::claim(std::uint32_t cell, std::uint64_t sequence) noexcept {
    return move(cell, sequence, Claim::QUEUED, Claim::WORKER);
}

bool OrderLink::refuse(const Order& order, Reason reason) noexcept {
    if (!claim(order.cell, order.sequence)) {
        return false;
    }
    return answer(Outcome{.ticket = order.ticket,
                          .generation = order.generation,
                          .slot = order.slot,
                          .cell = order.cell,
                          .status = SCADA_RESULT_REJECTED,
                          .sent = false,
                          .reason = static_cast<std::uint16_t>(reason)});
}

Claim OrderLink::holder(std::uint32_t cell) const noexcept {
    if (cell >= cells_.size()) {
        return Claim::FREE;
    }
    return static_cast<Claim>(cells_[cell].load(std::memory_order_acquire) &
                              CLAIM_MASK);
}

bool OrderLink::take_order(Order& out) noexcept {
    clear(order_fd_.get());
    return orders_.pop(out);
}

bool OrderLink::answer(const Outcome& outcome) noexcept {
    const bool posted = outcomes_.push(outcome);
    raise(outcome_fd_.get());
    return posted;
}

void publish_devices(OrderLink& link, const FailureTracker& failures,
                     std::size_t count) noexcept {
    const std::size_t devices = std::min(link.devices(), count);
    for (std::size_t device = 0; device < devices; ++device) {
        const auto index = static_cast<std::uint32_t>(device);
        link.device(device).publish(failures.state(index),
                                    failures.epoch(index));
    }
}

Outcome outcome_of(const OrderEnd& end, std::uint32_t generation,
                   std::uint32_t slot, std::uint32_t cell) noexcept {
    return Outcome{.ticket = end.ticket,
                   .generation = generation,
                   .slot = slot,
                   .cell = cell,
                   .status = end.answer.status,
                   .sent = end.sent,
                   .reason = static_cast<std::uint16_t>(end.answer.reason),
                   .raw = end.answer.raw,
                   .sent_ns = end.first_sent_ns,
                   .last_sent_ns = end.last_sent_ns};
}

}  // namespace scada::driver::detail
