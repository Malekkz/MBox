#ifndef SCADA_DRIVER_SRC_SPSC_RING_H
#define SCADA_DRIVER_SRC_SPSC_RING_H

// A single-producer, single-consumer ring of fixed records (driver
// interface contract 2.4: the orders to a worker and its outcomes back;
// decision D-151). The pattern of the log queues' ring (D-148): `tail_` is
// written by the producer only and `head_` by the consumer only; each
// publishes the slots before it with release, and the other side reads it
// with acquire, so a slot is never read and written at once, with no lock.
// The indexes count records since creation: at 2^64 they would wrap, which
// no process lives to see.

#include "scada/common/realtime.h"

#include <atomic>
#include <cstddef>
#include <type_traits>
#include <vector>

namespace scada::driver::detail {

template <typename T>
class SpscRing {
    // A record is copied in and out whole: no destructor runs in a slot.
    static_assert(std::is_trivially_copyable_v<T>);

public:
    // `capacity` records, at least 1 (0 is taken as 1). Allocates once.
    // May throw std::bad_alloc. Every slot is written here, so its pages
    // are touched, and under a process's MCL_ONFAULT lock locked, on this
    // thread: the producer's first pushes do not fault (#640, D-399).
    explicit SpscRing(std::size_t capacity)
        : slots_(capacity == 0 ? 1 : capacity) {}

    // Producer: copies `record` in and returns true, or false when full.
    SCADA_RT bool push(const T& record) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        const std::size_t head = head_.load(std::memory_order_acquire);
        if (tail - head == slots_.size()) {
            return false;
        }
        slots_[tail % slots_.size()] = record;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer: copies the oldest record into `out` and takes it; false
    // when empty.
    SCADA_RT bool pop(T& out) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        if (head == tail) {
            return false;
        }
        out = slots_[head % slots_.size()];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return slots_.size();
    }

private:
    std::vector<T> slots_;  // fixed size; never grows
    std::atomic<std::size_t> head_{0};
    std::atomic<std::size_t> tail_{0};
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SPSC_RING_H
