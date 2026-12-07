#include "scan_worker.h"

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/realtime_thread.h"

#include <pthread.h>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NS_PER_S = 1'000'000'000;

// The scan thread's stack (13.1): 256 KiB, a build setting shared with the
// protocol workers; the sanitizer builds give it more.
constexpr std::size_t SCAN_STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;

SCADA_RT std::int64_t now_ns() noexcept {
    timespec now{};
    (void)::clock_gettime(CLOCK_MONOTONIC, &now);
    return (static_cast<std::int64_t>(now.tv_sec) * NS_PER_S) + now.tv_nsec;
}

SCADA_RT timespec to_timespec(std::int64_t time_ns) noexcept {
    return timespec{.tv_sec = static_cast<time_t>(time_ns / NS_PER_S),
                    .tv_nsec = static_cast<long>(time_ns % NS_PER_S)};
}

}  // namespace

ScanWorker::~ScanWorker() {
    request_stop();
    join();
}

Status ScanWorker::start() noexcept {
    if (started_) {
        return {StatusCode::UNAVAILABLE, "the scan thread was started"};
    }
    pthread_attr_t attributes{};
    if (::pthread_attr_init(&attributes) != 0) {
        return {StatusCode::UNAVAILABLE, "no thread attributes"};
    }
    const bool sized =
        ::pthread_attr_setstacksize(&attributes, SCAN_STACK_BYTES) == 0;
    const int created = sized ? ::pthread_create(
                                    &thread_, &attributes,
                                    [](void* self) -> void* {
                                        static_cast<ScanWorker*>(self)->run();
                                        return nullptr;
                                    },
                                    this)
                              : -1;
    // Destroying attributes that were initialised cannot fail.
    (void)::pthread_attr_destroy(&attributes);
    if (created != 0) {
        return {StatusCode::UNAVAILABLE, "cannot start the scan thread"};
    }
    started_ = true;
    return {};
}

void ScanWorker::run() noexcept {
    // Outside the cycle: the scheduling is asked for once, and a refusal
    // leaves the normal scheduler (13.1's fallback mode).
    if (priority_ > 0) {
        const RealtimeOutcome outcome = try_realtime(priority_);
        realtime_applied_.store(outcome.applied, std::memory_order_relaxed);
        realtime_error_.store(outcome.error, std::memory_order_relaxed);
    }
    running_.store(true, std::memory_order_release);
    cycle_loop();
}

SCADA_RT void ScanWorker::cycle_loop() noexcept {
    std::int64_t next = now_ns();
    while (!stop_.load(std::memory_order_acquire)) {
        engine_->scan();
        progress_.fetch_add(1, std::memory_order_relaxed);
        next += period_ns_;
        const std::int64_t now = now_ns();
        if (next <= now) {
            // The scan took a period or more: the next starts at once, and
            // the missed periods are not caught up.
            overruns_.fetch_add(1, std::memory_order_relaxed);
            next = now;
            continue;
        }
        const timespec until = to_timespec(next);
        while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until,
                                 nullptr) == EINTR) {
        }
    }
}

void ScanWorker::request_stop() noexcept {
    stop_.store(true, std::memory_order_release);
}

void ScanWorker::join() noexcept {
    if (!started_) {
        return;
    }
    // The loop reads the flag once per period: the join is bounded by one
    // period and one scan.
    (void)::pthread_join(thread_, nullptr);
    started_ = false;
}

RealtimeOutcome ScanWorker::realtime() const noexcept {
    return RealtimeOutcome{
        .applied = realtime_applied_.load(std::memory_order_relaxed),
        .error = realtime_error_.load(std::memory_order_relaxed)};
}

}  // namespace scada::driver::detail
