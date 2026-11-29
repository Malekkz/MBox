#include "command_link.h"

#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/driver/failure.h"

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

void DeviceView::publish(DeviceStatus state) noexcept {
    const auto raw = static_cast<std::uint8_t>(state);
    // One writer, the worker: a plain load and store do.
    if (state_.load(std::memory_order_relaxed) == raw) {
        return;
    }
    // The epoch first: a reader that sees the new state sees the new
    // epoch too (both release, read with acquire).
    epoch_.fetch_add(1, std::memory_order_release);
    state_.store(raw, std::memory_order_release);
}

OrderLink::OrderLink(std::size_t capacity, std::size_t devices)
    : orders_(capacity), outcomes_(capacity), views_(devices) {}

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

bool OrderLink::admit(const Order& order) noexcept {
    if (in_flight() >= orders_.capacity() || !orders_.push(order)) {
        return false;
    }
    ++admitted_;
    raise(order_fd_.get());
    return true;
}

bool OrderLink::take_outcome(Outcome& out) noexcept {
    if (!outcomes_.pop(out)) {
        return false;
    }
    ++read_;
    return true;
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

}  // namespace scada::driver::detail
