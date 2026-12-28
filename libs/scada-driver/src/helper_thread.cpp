#include "helper_thread.h"

#include <pthread.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <string_view>
#include "helper_mailbox.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/stack_prefault.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/hal.h"
#include "scada/driver/realtime_thread.h"

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NS_PER_S = 1'000'000'000;

// The helper's stack (13.1): 256 KiB, the scan's build setting; the
// sanitizer builds give it more. Three quarters are prefaulted, as the
// scan's (D-312), so that #557's fix covers helpers too.
constexpr std::size_t HELPER_STACK_BYTES = SCADA_DRIVER_WORKER_STACK_BYTES;
constexpr std::size_t PREFAULT_BYTES = HELPER_STACK_BYTES / 4 * 3;

// The kernel's limit on a thread name, without its terminating zero.
constexpr std::size_t THREAD_NAME_LIMIT = 15;
// `io.h` and at most ten digits of a 32-bit index.
constexpr std::size_t INDEX_DIGITS = 10;
static_assert(HELPER_NAME_PREFIX.size() + INDEX_DIGITS <= THREAD_NAME_LIMIT);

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

SCADA_RT std::int64_t now_ns() noexcept {
    timespec now{};
    (void)::clock_gettime(CLOCK_MONOTONIC, &now);
    return (static_cast<std::int64_t>(now.tv_sec) * NS_PER_S) + now.tv_nsec;
}

SCADA_RT timespec to_timespec(std::int64_t time_ns) noexcept {
    return timespec{.tv_sec = static_cast<time_t>(time_ns / NS_PER_S),
                    .tv_nsec = static_cast<long>(time_ns % NS_PER_S)};
}

std::int64_t wall_ns() noexcept {
    timespec wall{};
    (void)::clock_gettime(CLOCK_REALTIME, &wall);
    return (static_cast<std::int64_t>(wall.tv_sec) * NS_PER_S) + wall.tv_nsec;
}

// Names the calling thread `io.h<index>`: 0, or the error.
int name_helper(std::uint32_t index) noexcept {
    std::array<char, THREAD_NAME_LIMIT + 1> name{};
    std::copy(HELPER_NAME_PREFIX.begin(), HELPER_NAME_PREFIX.end(),
              name.begin());
    char* const digits = name.data() + HELPER_NAME_PREFIX.size();
    const auto made =
        std::to_chars(digits, name.data() + THREAD_NAME_LIMIT, index);
    *made.ptr = '\0';
    return ::pthread_setname_np(::pthread_self(), name.data());
}

}  // namespace

HelperPriority helper_priority(int scan_priority, bool scan_realtime) noexcept {
    if (!scan_realtime) {
        return {.priority = 0, .reason = HelperRealtime::SCAN_NOT_REALTIME};
    }
    const int below = scan_priority - 1;
    if (below < 1) {
        return {.priority = 0, .reason = HelperRealtime::CLAMPED};
    }
    return {.priority = below, .reason = HelperRealtime::APPLIED};
}

HelperThread::~HelperThread() {
    request_stop();
    join();
}

Status HelperThread::start() noexcept {
    if (setup_.hal == nullptr || setup_.channel == nullptr ||
        setup_.mailbox == nullptr || setup_.clock == nullptr ||
        setup_.period == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "a helper needs its whole setup"};
    }
    if (started_) {
        return {StatusCode::UNAVAILABLE, "the helper thread was started"};
    }
    const Result<ThreadPolicy> started = start_normal_thread(
        thread_, HELPER_STACK_BYTES,
        [](void* self) -> void* {
            static_cast<HelperThread*>(self)->run();
            return nullptr;
        },
        this);
    if (!started.ok()) {
        return {StatusCode::UNAVAILABLE, "cannot start a helper thread"};
    }
    policy_ = started.value();
    started_ = true;
    return {};
}

void HelperThread::join() noexcept {
    if (!started_) {
        return;
    }
    (void)::pthread_join(thread_, nullptr);
    started_ = false;
}

void HelperThread::run() noexcept {
    const int named = name_helper(setup_.index);
    // Outside the cycle: the stack is faulted in, and under the process's
    // MCL_ONFAULT lock locked, before the first cycle (D-312).
    prefault_stack(PREFAULT_BYTES);
    bool scan_realtime = setup_.scan_realtime;
    if (setup_.scan_decided != nullptr) {
        // Outside the cycle: a bounded wait for the scan's decision, in steps
        // of 1 ms, so that a helper started before the scan's first cycle
        // still takes its priority from it.
        constexpr std::int64_t STEP_NS = 1'000'000;
        const std::int64_t until = now_ns() + SCAN_DECIDED_WAIT_NS;
        bool applied = false;
        while (!setup_.scan_decided(setup_.scan_context, applied) &&
               now_ns() < until && !stop_.load(std::memory_order_acquire)) {
            const timespec step = to_timespec(STEP_NS);
            (void)::clock_nanosleep(CLOCK_MONOTONIC, 0, &step, nullptr);
        }
        scan_realtime = applied;
    }
    const HelperPriority wanted =
        helper_priority(setup_.scan_priority, scan_realtime);
    RealtimeOutcome outcome{};
    if (wanted.priority > 0) {
        outcome = try_realtime(wanted.priority);
    }
    realtime_.store(wanted.priority > 0 && !outcome.applied
                        ? HelperRealtime::REFUSED
                        : wanted.reason,
                    std::memory_order_relaxed);
    // Kept for the main thread's records (log_start): a log queue has one
    // producer, so the helper pushes none (D-148).
    priority_.store(wanted.priority, std::memory_order_relaxed);
    realtime_error_.store(outcome.error, std::memory_order_relaxed);
    name_error_.store(named, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);
    cycle_loop();
    // Outside the cycle: the main thread's bounded wait is told (D-359).
    {
        const std::lock_guard<std::mutex> held(ended_mutex_);
        ended_ = true;
    }
    ended_cv_.notify_all();
}

bool HelperThread::wait_ended(std::int64_t until_ns) noexcept {
    if (!started_) {
        return true;
    }
    // `until_ns` is scada::monotonic_ns()'s clock, CLOCK_MONOTONIC. This
    // relies on libstdc++'s steady_clock being CLOCK_MONOTONIC with the same
    // epoch, and on its condition_variable::wait_until for steady_clock
    // waiting with pthread_cond_clockwait(CLOCK_MONOTONIC), so the deadline
    // is neither shifted nor moved by a change of the wall clock (the C++
    // review of PR 598).
    const std::chrono::steady_clock::time_point until{
        std::chrono::nanoseconds(until_ns)};
    std::unique_lock<std::mutex> held(ended_mutex_);
    return ended_cv_.wait_until(held, until, [this] { return ended_; });
}

SCADA_RT void HelperThread::cycle_loop() noexcept {
    std::int64_t next = now_ns();
    while (!stop_.load(std::memory_order_acquire)) {
        HalChannelState* const state = state_.load(std::memory_order_acquire);
        if (state != nullptr &&
            serve_request(*setup_.hal, *setup_.channel, *state, *setup_.mailbox,
                          *setup_.clock, &stop_, &abandoned_,
                          &state_)) {
            if (abandoned_.load(std::memory_order_acquire)) {
                return;  // given up on: nothing more (D-359)
            }
            served_.fetch_add(1, std::memory_order_relaxed);
        }
        progress_.fetch_add(1, std::memory_order_relaxed);
        // The scan's period as last asked for (a live re-time reaches the
        // helper at its next cycle, D-359).
        next += setup_.period->wanted_ns();
        const std::int64_t now = now_ns();
        if (next <= now) {
            // Overran: counted, and the next starts at once, not caught up.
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

void HelperThread::log_start(LogQueue& log) noexcept {
    if (logged_ || !running()) {
        return;
    }
    logged_ = true;
    const std::int64_t now = wall_ns();
    const std::string_view channel = setup_.channel->name;
    const int named = name_error_.load(std::memory_order_relaxed);
    if (named != 0) {
        (void)log.push(LogLevel::WARNING, now,
                       "helper thread not named: tools cannot find it by name",
                       {{"MESSAGE_ID", "io-helper-unnamed"},
                        {"CHANNEL", channel},
                        {"ERRNO", named == ERANGE ? "ERANGE" : "other"}});
    }
    const int wanted = priority_.load(std::memory_order_relaxed);
    // The priority fits 0 to 98, two digits.
    std::array<char, 4> digits{};
    const auto made =
        std::to_chars(digits.data(), digits.data() + digits.size(), wanted);
    const std::string_view priority(
        digits.data(), static_cast<std::size_t>(made.ptr - digits.data()));
    const HelperRealtime state = realtime();
    if (state == HelperRealtime::APPLIED) {
        (void)log.push(LogLevel::INFO, now,
                       "helper thread runs under SCHED_FIFO",
                       {{"MESSAGE_ID", "io-helper-realtime"},
                        {"CHANNEL", channel},
                        {"RT_PRIORITY", priority},
                        {"APPLIED", "true"}});
        return;
    }
    std::string_view reason = "scan-not-realtime";
    if (state == HelperRealtime::REFUSED) {
        reason = "refused";
    } else if (state == HelperRealtime::CLAMPED) {
        reason = "clamped";
    }
    (void)log.push(
        LogLevel::WARNING, now, "helper thread runs under the normal scheduler",
        {{"MESSAGE_ID", "io-helper-realtime"},
         {"CHANNEL", channel},
         {"RT_PRIORITY", priority},
         {"APPLIED", "false"},
         {"REASON", reason},
         {"ERRNO",
          state == HelperRealtime::REFUSED
              ? errno_name(realtime_error_.load(std::memory_order_relaxed))
              : "none"}});
}

}  // namespace scada::driver::detail
