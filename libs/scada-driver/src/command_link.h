#ifndef SCADA_DRIVER_SRC_COMMAND_LINK_H
#define SCADA_DRIVER_SRC_COMMAND_LINK_H

// What the command thread and one channel's worker share (driver interface
// contract 2.4; decisions D-151, D-181): the orders to the worker and its
// outcomes back, two single-producer, single-consumer rings of the
// channel's `max_pending_writes` each; one claim cell per order in flight,
// which the worker and the stop race for; the eventfd that wakes the worker
// for an order and the one that wakes the command thread for an outcome;
// and, per device, its state and epoch in one atomic word, which the worker
// publishes and check 8 reads (2.4, D-40). Review by a person: command
// handling.
//
// The command thread admits an order only while the orders it admitted,
// minus the outcomes it has read, are below the capacity (check 10, 2.4),
// so the outcome ring is never full when the worker posts: the worker never
// waits on it.

#include "scada/common/fd.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/failure.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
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
    // The value the device holds after the write (8.4, WriteValue::written):
    // a wo target's tag shows it on OK (8.10; the committee on 6b-3, Q5).
    // Never TEXT: no write carries text, so `written.text` is empty.
    TagValue written{};
};

// An order (8.1): the request, the generation it was taken in (0 until the
// generation change, slice 9), the command thread's slot that waits for
// its outcome and its dispatch ticket, unique for the life of the process
// (D-181); its claim cell and the cell's sequence when it was admitted
// (set by `admit`); the target, by index into the channel's devices, the
// device's points and its outputs; the device's epoch check 8 read; the
// list of writes it sends and its raw value (8.3, 8.4). `config_epoch`:
// the configuration its indexes are of, which a reload moves (D-217).
struct Order {
    scada_write_request request{};
    std::uint64_t ticket = 0;
    std::uint64_t sequence = 0;
    std::uint64_t epoch = 0;
    std::uint64_t config_epoch = 0;
    std::uint32_t generation = 0;
    std::uint32_t slot = 0;
    std::uint32_t cell = 0;
    std::uint32_t device = 0;
    std::uint32_t point = 0;
    std::uint32_t output = NO_OUTPUT;
    OrderList list = OrderList::VALUE;
    OrderValue value{};
};

// The one outcome of an order (2.4): its ticket, slot, claim cell and
// generation; the status (SCADA_RESULT_*), reason and raw code of its
// result; whether a first byte of it was sent, and when, for the write
// limits (8.9), and when its last step was sent, the freshness reference
// of its readback (D-180, D-181); both monotonic.
struct Outcome {
    std::uint64_t ticket = 0;
    std::uint32_t generation = 0;
    std::uint32_t slot = 0;
    std::uint32_t cell = 0;
    std::uint8_t status = SCADA_RESULT_REJECTED;
    bool sent = false;
    std::uint16_t reason = 0;
    std::uint32_t raw = 0;
    std::int64_t sent_ns = 0;
    std::int64_t last_sent_ns = 0;
};

// A device's state as its worker last published it and its epoch, in one
// word, so that a reader never sees the state of one publication with the
// epoch of another (D-181). The epoch moves at every change of the state:
// a restart (INITIALISING), a lost connection (CONNECTING) and any other
// change all move it (D-151, the rate reference's reset; D-180 check at
// execution).
class DeviceView {
public:
    // The state and epoch of one publication.
    struct Seen {
        DeviceStatus state = DeviceStatus::CONNECTING;
        std::uint64_t epoch = 0;
    };

    // Worker: the state now and its epoch, FailureTracker::epoch, below
    // 2^56.
    void publish(DeviceStatus state, std::uint64_t epoch) noexcept;
    // Worker, for a channel without an engine (a disabled one) and the
    // tests: the state now; moves the epoch by one if it changed.
    void publish(DeviceStatus state) noexcept;

    // Any thread: the state and the epoch of the last publication, read
    // together.
    [[nodiscard]] Seen seen() const noexcept {
        const std::uint64_t word = word_.load(std::memory_order_acquire);
        return Seen{.state = static_cast<DeviceStatus>(word & STATE_MASK),
                    .epoch = word >> STATE_BITS};
    }
    [[nodiscard]] DeviceStatus state() const noexcept { return seen().state; }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return seen().epoch; }

private:
    static constexpr unsigned STATE_BITS = 8;
    static constexpr std::uint64_t STATE_MASK = 0xFFU;
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

    // CONNECTING with epoch 0 until the worker's first publication, as the
    // tracker starts: a device that has not run yet takes no write (check 8
    // passes it to check 11, where the worker answers it).
    std::atomic<std::uint64_t> word_{
        static_cast<std::uint64_t>(DeviceStatus::CONNECTING)};
};

// How the worker side learns of an order (2.4). EVENTFD: a protocol worker
// waits on the link's order eventfd, which each admit raises. POLLED: the
// scan thread looks at the ring every cycle anyway, so no eventfd is made,
// raised or read, and a cycle without an outcome makes no call for the
// orders (13.3; D-335).
enum class OrderWake : std::uint8_t { EVENTFD, POLLED };

// Who holds an order's claim cell (D-181; the committee's Q3).
enum class Claim : std::uint8_t {
    FREE = 0,  // no order: the command thread may admit one in it
    QUEUED,    // admitted; nobody has claimed it yet
    WORKER,    // the worker claimed it at its first byte: it is executed
    STOPPED,   // the stop claimed it first: it is never sent
};

class OrderLink {
public:
    // `capacity`: the channel's `max_pending_writes`, at least 1; one view
    // per device. Allocates once. May throw std::bad_alloc.
    OrderLink(std::size_t capacity, std::size_t devices);

    // Makes the worker's order eventfd, unless `wake` is POLLED, and the
    // link's own copy of `outcome_wake`, the command thread's eventfd, raised
    // after each outcome (-1: none, a unit test). The copy is the link's so
    // that a worker that outlives the command thread (a stall, whose link is
    // leaked with it) never writes to a closed or reused descriptor
    // (review M4). UNAVAILABLE if either cannot be had.
    [[nodiscard]] Status open(int outcome_wake,
                              OrderWake wake = OrderWake::EVENTFD) noexcept;

    // --- The command thread ------------------------------------------------

    // Check 10: true and the order queued in a free claim cell, QUEUED,
    // its `cell` and `sequence` set, the worker woken, when the orders
    // admitted minus the outcomes read are below the capacity; false (BUSY)
    // otherwise, and nothing queued.
    [[nodiscard]] bool admit(Order& order) noexcept;
    // The next outcome, its claim cell freed; false when none waits.
    [[nodiscard]] bool take_outcome(Outcome& out) noexcept;
    // The stop's claim (9.2, 10): true when the order of `cell` admitted
    // with `sequence` was still QUEUED and is now STOPPED, so that it is
    // never sent; false when the worker claimed it first.
    [[nodiscard]] bool stop_claim(std::uint32_t cell,
                                  std::uint64_t sequence) noexcept;
    // Orders admitted whose outcome was not read yet.
    [[nodiscard]] std::size_t in_flight() const noexcept {
        return static_cast<std::size_t>(admitted_ - read_);
    }

    // --- The worker --------------------------------------------------------
    // The scan thread's mode (DI 13.3, 0.16; D-265), set once before the
    // worker side is first used and never changed after: `answer` (and so
    // `refuse` and HeldOrders::end) posts without raising the command
    // thread's eventfd, and the scan thread raises it itself, at most once
    // per cycle, with `wake_command`. A protocol worker leaves it unset.
    void set_deferred_wake(bool deferred) noexcept {
        deferred_wake_ = deferred;
    }
    // The next order, without touching the eventfd (a POLLED link has
    // none); false when none waits.
    SCADA_RT [[nodiscard]] bool next_order(Order& out) noexcept;
    // Raises the command thread's eventfd: one non-blocking `write` of 8
    // bytes. 0 when it is readable after the call: written, or EAGAIN (the
    // counter is full, so it was readable already; not retried), or no
    // eventfd (a unit test). Otherwise the errno of the write.
    SCADA_RT [[nodiscard]] int wake_command() noexcept;

    // The eventfd readable while an order may wait; the worker waits on it
    // (worker.h) and reads it with `take_order`. -1 for a POLLED link.
    [[nodiscard]] int order_wake() const noexcept { return order_fd_.get(); }
    // Wakes the worker as an order does, with none: a reload's hand-over
    // (D-218). Any thread.
    void wake_worker() noexcept;
    // The next order; false when none waits. Clears the order eventfd
    // first, so that an order queued after this call wakes the worker
    // again.
    [[nodiscard]] bool take_order(Order& out) noexcept;
    // The worker's claim at an order's first byte, or before it posts an
    // outcome of which nothing was sent: true when the order of `cell`
    // admitted with `sequence` was QUEUED and is now WORKER's; false when
    // the stop claimed it first, or the cell holds another order. Never
    // waits (SCADA_RT).
    SCADA_RT [[nodiscard]] bool claim(std::uint32_t cell,
                                      std::uint64_t sequence) noexcept;
    // Posts the outcome of an order the worker claimed and wakes the
    // command thread. Never full while the command thread keeps to check
    // 10; false if it is (a broken invariant), and the outcome is lost.
    bool answer(const Outcome& outcome) noexcept;
    // Ends `order` with nothing sent, REJECTED for `reason`: claims its
    // cell and posts the outcome; true when posted. False, and nothing
    // posted, when the stop claimed it first: the command thread answered
    // it (D-181; the committee's K1 on PR 214).
    bool refuse(const Order& order, Reason reason) noexcept;
    // The same with `status`: ABORTED NOT_STARTED for an order a reload
    // ended before it started (the lead's B2; D-218).
    bool refuse(const Order& order, std::uint8_t status,
                Reason reason) noexcept;

    // The OK of a READ_NOW whose point the scan just read (8.14; D-335):
    // claims its cell and posts the outcome, as `refuse` does.
    bool answer_read(const Order& order) noexcept {
        return refuse(order, SCADA_RESULT_OK, Reason::NONE);
    }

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
    // The link's copy of the command thread's eventfd, the one
    // `wake_command` writes (tests: conformance test 29 checks that the
    // scan thread writes no other descriptor).
    [[nodiscard]] int command_wake() const noexcept {
        return outcome_fd_.get();
    }
    // Who holds the cell now, and its sequence (tests).
    [[nodiscard]] Claim holder(std::uint32_t cell) const noexcept;

private:
    static constexpr unsigned CLAIM_BITS = 2;
    static constexpr std::uint64_t CLAIM_MASK = 0x3U;
    [[nodiscard]] static constexpr std::uint64_t word(std::uint64_t sequence,
                                                      Claim claim) noexcept {
        return (sequence << CLAIM_BITS) | static_cast<std::uint64_t>(claim);
    }
    // One CAS from `from` to `into` of the cell's word for `sequence`.
    bool move(std::uint32_t cell, std::uint64_t sequence, Claim from,
              Claim into) noexcept;

    SpscRing<Order> orders_;
    SpscRing<Outcome> outcomes_;
    // One per order in flight, sized once (atomics never move). The word is
    // the cell's sequence, moved at each admit, above its Claim: an order
    // of a cell's earlier use never claims a later one (D-181).
    std::vector<std::atomic<std::uint64_t>> cells_;
    // The command thread's free cells, reserved to their count.
    std::vector<std::uint32_t> free_cells_;
    // Sized once: a DeviceView holds atomics and never moves.
    std::vector<DeviceView> views_;
    Fd order_fd_;
    Fd outcome_fd_;  // the link's copy of the command thread's eventfd
    // The command thread's counts (check 10).
    std::uint64_t admitted_ = 0;
    std::uint64_t read_ = 0;
    // The worker side's: see set_deferred_wake.
    bool deferred_wake_ = false;
};

// The orders a worker's engine holds (D-181): each order's claim cell and
// where its outcome goes, in a table reserved to the link's capacity. The
// worker's claim at an order's first byte and its end go through here, so
// that an order the stop claimed first is never sent and never answered
// by the worker (the committee's K8 on PR 214). The worker's thread only.
class HeldOrders {
public:
    // Reserves room for `capacity` orders, the link's. May throw
    // std::bad_alloc.
    void reserve(std::size_t capacity);
    // True and `order` held; false, and nothing held, when the table is
    // full. Never allocates.
    SCADA_RT [[nodiscard]] bool hold(const Order& order) noexcept;
    // The claim at the first byte: true when `ticket` is held and the
    // worker won its cell in `link`. False when it is not held, or when the
    // stop claimed it first: it is then no longer held, so nothing of it is
    // sent and `end` posts nothing for it.
    SCADA_RT [[nodiscard]] bool claim(OrderLink& link,
                                      std::uint64_t ticket) noexcept;
    // Posts the outcome of the held order `end` names to `link`, and drops
    // it; false, and nothing posted, when it is not held.
    bool end(OrderLink& link, const OrderEnd& end) noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return held_.size(); }
    // The ticket of the first order held; 0 when none is (D-420: the
    // engine's owner ends what is left).
    [[nodiscard]] std::uint64_t first_ticket() const noexcept {
        return held_.empty() ? 0 : held_.front().ticket;
    }

private:
    struct Held {
        std::uint64_t ticket = 0;
        std::uint64_t sequence = 0;
        std::uint32_t cell = 0;
        std::uint32_t slot = 0;
        std::uint32_t generation = 0;
    };
    // The index of `ticket`, or held_.size().
    [[nodiscard]] std::size_t find(std::uint64_t ticket) const noexcept;
    void drop(std::size_t index) noexcept;

    std::vector<Held> held_;
};

// The worker's publication (check 8; D-181): the state of each of the
// link's devices, at most `count`, with the tracker's epoch, the one the
// engine compares an order's with at execution (the committee's SHOULD 6
// on PR 214).
void publish_devices(OrderLink& link, const FailureTracker& failures,
                     std::size_t count) noexcept;

// The outcome the worker posts for an order the engine ended (D-181): its
// ticket and result, whether a first byte was sent, the first send's time
// (the write limits, 8.9) and the last's (the freshness reference, SHOULD
// 7 on PR 214), for the slot, generation and claim cell it was admitted
// with.
[[nodiscard]] Outcome outcome_of(const OrderEnd& end, std::uint32_t generation,
                                 std::uint32_t slot,
                                 std::uint32_t cell) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_LINK_H
