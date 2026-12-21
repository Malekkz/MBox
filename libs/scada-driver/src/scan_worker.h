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
#include "scada/driver/realtime_thread.h"
#include "scan_engine.h"

#include <pthread.h>
#include <atomic>
#include <cstdint>
#include <memory>

namespace scada::driver::detail {

class ScanWorker {
public:
    // `engine` must outlive the worker. `period_ns` is the scan period
    // (13.1: the fastest control task period, default 10 ms), above 0.
    // `priority` is the SCHED_FIFO priority asked for at the thread's
    // start (`realtime.io_priority`), 0 for none.
    ScanWorker(ScanEngine& engine, std::int64_t period_ns,
               int priority) noexcept
        : engine_(&engine), period_ns_(period_ns), priority_(priority) {}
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
    void set_cycle_hook(void (*hook)(void*) noexcept, void* context) noexcept {
        hook_ = hook;
        hook_context_ = context;
    }
    // Starts the scan thread with a 256 KiB stack (13.1). The calling
    // thread must have blocked the stop signals: the new thread inherits
    // its mask (DI 2.4). INVALID_ARGUMENT for a period of 0 or less, which
    // would make the loop spin; UNAVAILABLE if the thread cannot be had,
    // or if it was started before.
    [[nodiscard]] Status start() noexcept;

    // The cycle loop on the calling thread until a stop: for a probe that
    // traces one thread's system calls (conformance test 29). start()
    // runs it on its own thread. With a period of 0 or less it returns at
    // once, before any scan.
    void run() noexcept;

    // Any thread. The loop ends at its next cycle boundary.
    void request_stop() noexcept;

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

    ScanEngine* engine_;
    std::int64_t period_ns_;
    int priority_;
    std::shared_ptr<LogQueue> log_;
    void (*hook_)(void*) noexcept = nullptr;
    void* hook_context_ = nullptr;
    pthread_t thread_{};
    bool started_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> realtime_applied_{false};
    std::atomic<int> realtime_error_{0};
    std::atomic<std::uint64_t> progress_{0};
    std::atomic<std::uint64_t> overruns_{0};
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_SCAN_WORKER_H
