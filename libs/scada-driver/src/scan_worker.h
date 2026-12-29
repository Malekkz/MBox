#ifndef SCADA_DRIVER_SRC_SCAN_WORKER_H
#define SCADA_DRIVER_SRC_SCAN_WORKER_H

// The scan thread of local I/O (driver interface contract 13.1, 13.3;
// #287, D-252): one scan of the engine per period, then clock_nanosleep to
// the next period on CLOCK_MONOTONIC. It makes no other system call in the
// cycle (13.3): a stop is a flag it reads once per cycle, so it ends within
// one period.

#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/realtime_thread.h"
#include "scan_engine.h"

#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

namespace scada::driver::detail {

// The scan period across a re-time (DI 13.1, D-317, D-323). Another thread
// asks for a period with one release store (`request`); the scan thread
// takes it at its next sleep (`advance`), the cycle boundary, with one
// acquire load. The next wake is then the last wake plus the new period:
// no cycle is skipped and none is caught up.
//
// The stall limit's period (`limit_period_ns`) is written by the scan
// thread alone, so no other thread can lower it under a cycle in flight.
// At the sleep that takes a new period it becomes max(old, new): the
// straddling cycle is allowed 3 × max(old, new) + 1 s (`scan_stall_limit_ns`).
// At the next sleep, once the first full cycle at the new period has run,
// it becomes the new period.
class ScanPeriod {
public:
    // `period_ns` above 0 for a scan to run.
    explicit ScanPeriod(std::int64_t period_ns) noexcept
        : wanted_(period_ns), limit_(period_ns), applied_(period_ns) {}

    // Any thread: the period from the scan thread's next sleep on. False,
    // and nothing changes, for a period of 0 or less.
    bool request(std::int64_t period_ns) noexcept {
        if (period_ns <= 0) {
            return false;
        }
        wanted_.store(period_ns, std::memory_order_release);
        return true;
    }

    // Scan thread, once per cycle: the wake that follows `last_wake_ns`,
    // after taking a period asked for. Saturates.
    SCADA_RT std::int64_t advance(std::int64_t last_wake_ns) noexcept {
        const std::int64_t wanted = wanted_.load(std::memory_order_acquire);
        if (wanted != applied_) {
            limit_.store(std::max(applied_, wanted), std::memory_order_release);
            applied_ = wanted;
            settling_ = true;
        } else if (settling_) {
            limit_.store(applied_, std::memory_order_release);
            settling_ = false;
        }
        constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
        return last_wake_ns > MAX - applied_ ? MAX : last_wake_ns + applied_;
    }

    // Any thread: the period the stall limit is taken from.
    [[nodiscard]] std::int64_t limit_period_ns() const noexcept {
        return limit_.load(std::memory_order_acquire);
    }
    // Any thread: the period last asked for (the first, if none since).
    [[nodiscard]] std::int64_t wanted_ns() const noexcept {
        return wanted_.load(std::memory_order_acquire);
    }

private:
    std::atomic<std::int64_t> wanted_;
    std::atomic<std::int64_t> limit_;
    // The scan thread's own.
    std::int64_t applied_;
    bool settling_ = false;
};

class ScanWorker {
public:
    // `engine` must outlive the worker. `period` is the scan period (13.1:
    // the fastest control task period, default 10 ms), borrowed: it is the
    // one source of the period, its owner's (ScanThread's), and must
    // outlive the worker. `priority` is the SCHED_FIFO priority asked for at
    // the thread's start (`realtime.io_priority`), 0 for none.
    ScanWorker(ScanEngine& engine, ScanPeriod& period, int priority) noexcept
        : engine_(&engine), period_(&period), priority_(priority) {}
    // As above, for a worker made alone (tests, the trace probe): it owns
    // its period, `period_ns`, above 0; `set_period` changes it.
    ScanWorker(ScanEngine& engine, std::int64_t period_ns,
               int priority) noexcept
        : engine_(&engine),
          owned_(std::in_place, period_ns),
          period_(&*owned_),
          priority_(priority) {}
    ScanWorker(const ScanWorker&) = delete;
    ScanWorker& operator=(const ScanWorker&) = delete;
    ScanWorker(ScanWorker&&) = delete;
    ScanWorker& operator=(ScanWorker&&) = delete;
    // Stops and joins a started thread: bounded by one period and one scan.
    ~ScanWorker();

    // Before start() or run(): the queue of the scan thread's log records
    // (DI 11.3, D-148). The thread pushes one record at its start, outside
    // the cycle: SCHED_FIFO applied, or refused with its errno (D-252).
    // Without a queue, nothing is logged.
    void set_log(std::shared_ptr<LogQueue> queue) noexcept {
        log_ = std::move(queue);
    }

    // Before start() or run(): called on the scan thread after each scan,
    // with `context`; it must be SCADA_RT (no allocation, no lock, no
    // system call). None by default. The scan thread of a driver process
    // publishes its tag sinks' counts from it (107-c1b1, D-305).
    // For tests only (D-410), before start() or run(): 13.1's slow-call
    // rule is armed as under SCHED_FIFO whatever the scheduling. The policy
    // itself is not changed, and `io-scan-realtime` reports the real one;
    // one WARNING `io-realtime-assumed` says the rule is armed by
    // assumption. False by default; only a test's command line sets it.
    void assume_realtime_for_tests(bool assumed) noexcept {
        assume_realtime_ = assumed;
    }
    void set_cycle_hook(void (*hook)(void*) noexcept, void* context) noexcept {
        hook_ = hook;
        hook_context_ = context;
    }
    // Starts the scan thread with a 256 KiB stack (13.1), created under the
    // normal scheduler whatever the caller's policy (or the caller's where
    // the kernel refuses that, `policy`); it asks for SCHED_FIFO itself at
    // its start (D-252, D-349). The calling thread must have blocked the
    // stop signals: the new thread inherits its mask (DI 2.4). INVALID_ARGUMENT
    // for a period of 0 or less, which would make the loop spin; UNAVAILABLE if
    // the thread cannot be had, or if it was started before.
    [[nodiscard]] Status start() noexcept;
    // How `start` created the thread (D-349). Main thread, after `start`.
    [[nodiscard]] ThreadPolicy policy() const noexcept { return policy_; }

    // The cycle loop on the calling thread until a stop: for a probe that
    // traces one thread's system calls (conformance test 29). start()
    // runs it on its own thread. With a period of 0 or less it returns at
    // once, before any scan.
    void run() noexcept;

    // Any thread. The loop ends at its next cycle boundary.
    void request_stop() noexcept;

    // Any thread: the scan period from the next cycle boundary on, a live
    // re-time (ScanPeriod; D-323). False, and nothing changes, for a period
    // of 0 or less.
    bool set_period(std::int64_t period_ns) noexcept {
        return period_->request(period_ns);
    }
    // Any thread: the period the stall limit is taken from (ScanPeriod).
    [[nodiscard]] std::int64_t limit_period_ns() const noexcept {
        return period_->limit_period_ns();
    }

    // Joins a started thread after request_stop(); at once if none.
    void join() noexcept;

    // Moves once per cycle: the watchdog's counter (2.6). Any thread.
    [[nodiscard]] std::uint64_t progress() const noexcept {
        return progress_.load(std::memory_order_relaxed);
    }

    // Cycles that began after their period's start had already passed
    // (the scan took longer than the period). Any thread.
    [[nodiscard]] std::uint64_t overruns() const noexcept {
        return overruns_.load(std::memory_order_relaxed);
    }

    // The outcome of asking for SCHED_FIFO, once the loop has begun; not
    // applied before. The slow-call rule of 13.1 moves a channel only when
    // it was applied.
    [[nodiscard]] RealtimeOutcome realtime() const noexcept;

    // The loop has begun its first cycle. Any thread.
    [[nodiscard]] bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

private:
    SCADA_RT void cycle_loop() noexcept;
    void log_realtime(const RealtimeOutcome& outcome) noexcept;
    void log_realtime_assumed() noexcept;

    ScanEngine* engine_;
    std::optional<ScanPeriod> owned_;
    ScanPeriod* period_;
    int priority_;
    std::shared_ptr<LogQueue> log_;
    void (*hook_)(void*) noexcept = nullptr;
    void* hook_context_ = nullptr;
    pthread_t thread_{};
    bool started_ = false;
    ThreadPolicy policy_ = ThreadPolicy::NORMAL;  // main thread
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> realtime_applied_{false};
    bool assume_realtime_ = false;
    std::atomic<int> realtime_error_{0};
    std::atomic<std::uint64_t> progress_{0};
    std::atomic<std::uint64_t> overruns_{0};
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_WORKER_H
