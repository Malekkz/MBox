#include "scan_worker.h"

#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/stack_prefault.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/realtime_thread.h"

#include <pthread.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string_view>

namespace scada::driver::detail {

namespace {

// strerrorname_np is not in every C library: the name is spelled here for
// the two refusals pthread_setschedparam documents.
std::string_view errno_name(int error) noexcept {
    switch (error) {
        case EPERM:
            return "EPERM";
        case EINVAL:
            return "EINVAL";
        default:
            return "other";
    }
}

constexpr std::int64_t NS_PER_S = 1'000'000'000;

// The scan thread's stack (13.1): 256 KiB, a build setting shared with the
// protocol workers; the sanitizer builds give it more.
constexpr std::size_t SCAN_STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;
// What `run` prefaults of that stack: three quarters, the rest left for
// the frames above it and for a sanitizer's larger frames.
constexpr std::size_t PREFAULT_BYTES = SCAN_STACK_BYTES / 4 * 3;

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
    if (period_->wanted_ns() <= 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "the scan period must be above 0"};
    }
    if (started_) {
        return {StatusCode::UNAVAILABLE, "the scan thread was started"};
    }
    // Under the normal scheduler until `run` asks for SCHED_FIFO: a
    // refusal, or a priority of 0, leaves that one, never the creator's
    // unless SCHED_IDLE may not be left (INHERITED) (13.1's fallback mode;
    // D-252, D-349).
    const Result<ThreadPolicy> started = start_normal_thread(
        thread_, SCAN_STACK_BYTES,
        [](void* self) -> void* {
            static_cast<ScanWorker*>(self)->run();
            return nullptr;
        },
        this);
    if (!started.ok()) {
        return {StatusCode::UNAVAILABLE, "cannot start the scan thread"};
    }
    policy_ = started.value();
    started_ = true;
    return {};
}

void ScanWorker::run() noexcept {
    if (period_->wanted_ns() <= 0) {
        return;
    }
    // Outside the cycle: the stack's pages are faulted in, and under the
    // process's MCL_ONFAULT lock locked, before the first cycle (D-312).
    prefault_stack(PREFAULT_BYTES);
    // Outside the cycle: the scheduling is asked for once, and a refusal
    // leaves the normal scheduler (13.1's fallback mode).
    bool applied = false;
    if (priority_ > 0) {
        const RealtimeOutcome outcome = try_realtime(priority_);
        applied = outcome.applied;
        realtime_applied_.store(outcome.applied, std::memory_order_relaxed);
        realtime_error_.store(outcome.error, std::memory_order_relaxed);
        log_realtime(outcome);
    }
    if (assume_realtime_) {
        log_realtime_assumed();
    }
    // 13.1's slow-call rule acts only under SCHED_FIFO (D-359, D-410), or
    // under a test's assumption of it; the engine is this thread's.
    engine_->arm_slow_rule(applied || assume_realtime_);
    running_.store(true, std::memory_order_release);
    cycle_loop();
}

SCADA_RT void ScanWorker::cycle_loop() noexcept {
    std::int64_t next = now_ns();
    while (!stop_.load(std::memory_order_acquire)) {
        engine_->scan();
        if (hook_ != nullptr) {
            hook_(hook_context_);
        }
        progress_.fetch_add(1, std::memory_order_relaxed);
        next = period_->advance(next);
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

void ScanWorker::log_realtime_assumed() noexcept {
    if (log_ == nullptr) {
        return;
    }
    timespec wall{};
    (void)::clock_gettime(CLOCK_REALTIME, &wall);
    const std::int64_t wall_ns =
        (static_cast<std::int64_t>(wall.tv_sec) * NS_PER_S) + wall.tv_nsec;
    (void)log_->push(LogLevel::WARNING, wall_ns,
                     "realtime assumed for tests: the slow-call rule is "
                     "armed whatever the scan's scheduling",
                     {{"MESSAGE_ID", "io-realtime-assumed"}});
}

void ScanWorker::log_realtime(const RealtimeOutcome& outcome) noexcept {
    if (log_ == nullptr) {
        return;
    }
    timespec wall{};
    (void)::clock_gettime(CLOCK_REALTIME, &wall);
    const std::int64_t wall_ns =
        (static_cast<std::int64_t>(wall.tv_sec) * NS_PER_S) + wall.tv_nsec;
    // The priority fits 1 to 99, two digits.
    std::array<char, 4> priority{};
    const auto made = std::to_chars(
        priority.data(), priority.data() + priority.size(), priority_);
    const std::string_view asked(
        priority.data(), static_cast<std::size_t>(made.ptr - priority.data()));
    if (outcome.applied) {
        (void)log_->push(LogLevel::INFO, wall_ns,
                         "scan thread runs under SCHED_FIFO",
                         {{"MESSAGE_ID", "io-scan-realtime"},
                          {"RT_PRIORITY", asked},
                          {"APPLIED", "true"}});
        return;
    }
    const std::string_view error = errno_name(outcome.error);
    (void)log_->push(LogLevel::WARNING, wall_ns,
                     "scan thread runs without SCHED_FIFO: slow calls are "
                     "counted, never acted on",
                     {{"MESSAGE_ID", "io-scan-realtime"},
                      {"RT_PRIORITY", asked},
                      {"APPLIED", "false"},
                      {"ERRNO", error}});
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
