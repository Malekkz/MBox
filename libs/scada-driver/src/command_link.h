#ifndef SCADA_DRIVER_SRC_COMMAND_LINK_H
#define SCADA_DRIVER_SRC_COMMAND_LINK_H

// What the command thread and one channel's worker share (driver interface
// contract 2.4; decision D-151): the orders to the worker and its outcomes
// back, two single-producer, single-consumer rings of the channel's
// `max_pending_writes` each; the eventfd that wakes the worker for an order
// and the one that wakes the command thread for an outcome; and, per
// device, its state and an epoch in atomics, which the worker publishes and
// check 8 reads (2.4, D-40). Review by a person: command handling.
//
// The command thread admits an order only while the orders it admitted,
// minus the outcomes it has read, are below the capacity (check 10, 2.4),
// so the outcome ring is never full when the worker posts: the worker never
// waits on it.

#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/driver/failure.h"
#include "scada/driver/raw_value.h"
#include "scada/tag/scada_tag.h"
#include "spsc_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace scada::driver::detail {

// No output: an order of a READ_NOW, which names a point (8.14).
inline constexpr std::uint32_t NO_OUTPUT = 0xFFFF'FFFFU;

// The raw value of a setpoint as the checks converted it (8.4), without
// the borrowed bytes of a RawValue: an order is a plain record.
struct OrderValue {
    RawKind kind = RawKind::UNSIGNED;
    std::uint8_t width = 0;
    std::uint64_t pattern = 0;
    std::int64_t number_i = 0;
    std::uint64_t number_u = 0;
    double number_f = 0.0;
};

// An order (8.1): the request, the generation it was taken in (0 until the
// generation change, slice 9), the command thread's slot that waits for
// its outcome, and the target, by index into the channel's devices, the
// device's points and its outputs.
struct Order {
    scada_write_request request{};
    std::uint32_t generation = 0;
    std::uint32_t slot = 0;
    std::uint32_t device = 0;
    std::uint32_t point = 0;
    std::uint32_t output = NO_OUTPUT;
    OrderValue value{};
};

// The one outcome of an order (2.4): its slot and generation, the status
// (SCADA_RESULT_*), reason and raw code of its result, and whether a first
// byte of it was sent, and when (monotonic), for the write limits (8.9).
struct Outcome {
    std::uint32_t generation = 0;
    std::uint32_t slot = 0;
    std::uint8_t status = SCADA_RESULT_REJECTED;
    bool sent = false;
    std::uint16_t reason = 0;
    std::uint32_t raw = 0;
    std::int64_t sent_ns = 0;
};

// A device's state as its worker last published it, and its epoch, moved
// at every change of the state: a restart (INITIALISING), a lost connection
// (CONNECTING) and any other change all move it (D-151, the rate
// reference's reset).
class DeviceView {
public:
    // Worker: the state now; moves the epoch if it changed.
    void publish(DeviceStatus state) noexcept;

    // Any thread: the state and the epoch last published.
    [[nodiscard]] DeviceStatus state() const noexcept {
        return static_cast<DeviceStatus>(
            state_.load(std::memory_order_acquire));
    }
    [[nodiscard]] std::uint64_t epoch() const noexcept {
        return epoch_.load(std::memory_order_acquire);
    }

private:
    // CONNECTING until the worker's first publication: a device that has
    // not run yet takes no write (check 8 passes it to check 11, where the
    // worker answers it).
    std::atomic<std::uint8_t> state_{
        static_cast<std::uint8_t>(DeviceStatus::CONNECTING)};
    std::atomic<std::uint64_t> epoch_{0};
};

class OrderLink {
public:
    // `capacity`: the channel's `max_pending_writes`, at least 1; one view
    // per device. Allocates once. May throw std::bad_alloc.
    OrderLink(std::size_t capacity, std::size_t devices);

    // Makes the worker's order eventfd, and the link's own copy of
    // `outcome_wake`, the command thread's eventfd, raised after each
    // outcome (-1: none, a unit test). The copy is the link's so that a
    // worker that outlives the command thread (a stall, whose link is
    // leaked with it) never writes to a closed or reused descriptor
    // (review M4). UNAVAILABLE if either cannot be had.
    [[nodiscard]] Status open(int outcome_wake) noexcept;

    // --- The command thread ------------------------------------------------

    // Check 10: true and the order queued, the worker woken, when the
    // orders admitted minus the outcomes read are below the capacity;
    // false (BUSY) otherwise, and nothing queued.
    [[nodiscard]] bool admit(const Order& order) noexcept;
    // The next outcome; false when none waits.
    [[nodiscard]] bool take_outcome(Outcome& out) noexcept;
    // Orders admitted whose outcome was not read yet.
    [[nodiscard]] std::size_t in_flight() const noexcept {
        return static_cast<std::size_t>(admitted_ - read_);
    }

    // --- The worker --------------------------------------------------------

    // The eventfd readable while an order may wait; the worker waits on it
    // (worker.h) and reads it with `take_order`.
    [[nodiscard]] int order_wake() const noexcept { return order_fd_.get(); }
    // The next order; false when none waits. Clears the order eventfd
    // first, so that an order queued after this call wakes the worker
    // again.
    [[nodiscard]] bool take_order(Order& out) noexcept;
    // Posts the outcome of an order and wakes the command thread. Never
    // full while the command thread keeps to check 10; false if it is
    // (a broken invariant), and the outcome is lost.
    bool answer(const Outcome& outcome) noexcept;

    // --- Either ------------------------------------------------------------

    [[nodiscard]] DeviceView& device(std::size_t index) noexcept {
        return views_[index];
    }
    [[nodiscard]] const DeviceView& device(std::size_t index) const noexcept {
        return views_[index];
    }
    [[nodiscard]] std::size_t devices() const noexcept { return views_.size(); }
    [[nodiscard]] std::size_t capacity() const noexcept {
        return orders_.capacity();
    }

private:
    SpscRing<Order> orders_;
    SpscRing<Outcome> outcomes_;
    // Sized once: a DeviceView holds atomics and never moves.
    std::vector<DeviceView> views_;
    Fd order_fd_;
    Fd outcome_fd_;  // the link's copy of the command thread's eventfd
    // The command thread's counts (check 10).
    std::uint64_t admitted_ = 0;
    std::uint64_t read_ = 0;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_LINK_H
