#ifndef SCADA_DRIVER_SRC_HELPER_THREAD_H
#define SCADA_DRIVER_SRC_HELPER_THREAD_H
// A helper thread of `scada-io` (driver interface contract 13.1, 13.5;
// D-359): it serves one channel whose HAL calls may sleep on a bus. Each
// cycle it serves the request the scan posted in the channel's mailbox
// (set_safe_state, write_outputs, read_inputs, in 13.5's order) and answers
// it; it never writes a tag and takes no lock the scan takes. It runs at
// the scan period, read each cycle from the scan's period so that a live
// re-time reaches it at its next cycle. Review by a person: fail-safe
// output behaviour.
#include <pthread.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include "helper_mailbox.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/realtime_thread.h"
#include "scada/driver/transport.h"
#include "scan_worker.h"

namespace scada::driver::detail {

// Why a helper runs without SCHED_FIFO (`io-helper-realtime`, DI 11.3).
enum class HelperRealtime : std::uint8_t {
    APPLIED = 0,        // SCHED_FIFO at the scan's priority minus 1
    SCAN_NOT_REALTIME,  // the scan has no SCHED_FIFO, so neither has it
    CLAMPED,            // the scan's priority minus 1 is below 1
    REFUSED,            // the kernel refused it (ERRNO)
};

// The priority a helper asks for under a scan at `scan_priority` that got
// SCHED_FIFO (`scan_realtime`), and why there is none: one below the
// scan's, so the helper never preempts it (D-359). 0 with the reason when
// there is none.
struct HelperPriority {
    int priority = 0;
    HelperRealtime reason = HelperRealtime::SCAN_NOT_REALTIME;
};
[[nodiscard]] HelperPriority helper_priority(int scan_priority,
                                             bool scan_realtime) noexcept;

// The thread's name, `io.h<channel index>` (13.1; D-359), within the
// kernel's 15 characters.
inline constexpr std::string_view HELPER_NAME_PREFIX = "io.h";

class HelperThread {
public:
    // Everything is borrowed and must outlive the thread: the HAL, the
    // channel's compiled form, its mailbox, the clock that times the calls
    // and the scan's period. `index` is the channel's index, for the name.
    struct Setup {
        const Hal* hal = nullptr;
        const CompiledChannel* channel = nullptr;
        HelperMailbox* mailbox = nullptr;
        const Clock* clock = nullptr;
        const ScanPeriod* period = nullptr;
        std::uint32_t index = 0;
        // The scan's SCHED_FIFO priority and whether it got it.
        int scan_priority = 0;
        bool scan_realtime = false;
        // If set, read at the helper's start, outside its cycle, in place of
        // `scan_realtime`: true once the scan's request is decided, with
        // `applied` set. The helper waits for it at most
        // SCAN_DECIDED_WAIT_NS (a helper can start before the scan's first
        // cycle), then runs under the normal scheduler if still undecided.
        bool (*scan_decided)(const void* context,
                             bool& applied) noexcept = nullptr;
        const void* scan_context = nullptr;
    };

    // How long a helper's start waits for the scan's real-time decision.
    static constexpr std::int64_t SCAN_DECIDED_WAIT_NS = 1'000'000'000;

    explicit HelperThread(const Setup& setup) noexcept : setup_(setup) {}
    // What the helper was built on (for tests: #687).
    [[nodiscard]] const Setup& setup() const noexcept { return setup_; }
    HelperThread(const HelperThread&) = delete;
    HelperThread& operator=(const HelperThread&) = delete;
    HelperThread(HelperThread&&) = delete;
    HelperThread& operator=(HelperThread&&) = delete;
    // Stops and joins a started thread.
    ~HelperThread();

    // Main thread. Starts the thread with a 256 KiB stack under the normal
    // scheduler, whatever the caller's (`start_normal_thread`, D-349); the
    // thread prefaults its stack as the scan does (D-312) and asks for
    // SCHED_FIFO itself (helper_priority). The calling thread must have
    // blocked the stop signals. INVALID_ARGUMENT for a setup with a null
    // part; UNAVAILABLE if the thread cannot be had, or was started before.
    [[nodiscard]] Status start() noexcept;
    // Main thread, outside the cycle: the channel's state, which the helper
    // owns from its next cycle (13.5: one release store, read with acquire).
    // Null: no state; the helper idles. The state must not be taken back
    // while the thread runs (D-359: only its holder gives it back). After a
    // call that answered GONE the helper lets it go itself (D-406), before
    // its answer: the next state comes from a later hand_over.
    void hand_over(HalChannelState* state) noexcept {
        state_.store(state, std::memory_order_release);
    }
    // Any thread. The loop ends at its next cycle boundary; the request in
    // progress makes no read_inputs from now on, only the writes the
    // stop's rows need (D-359).
    void request_stop() noexcept {
        stop_.store(true, std::memory_order_release);
    }
    // Main thread, after request_stop(): true once the loop has ended, or
    // false at `until_ns` (CLOCK_MONOTONIC) if it has not. Waits on a
    // condition variable the thread signals as it ends, outside its cycle.
    [[nodiscard]] bool wait_ended(std::int64_t until_ns) noexcept;
    // Main thread, past the bounded wait (D-359; the systems review of the
    // f1b plan): the thread does nothing more after the call it is in: no
    // further HAL call, no answer published, no shared state touched. Its
    // object, and what it borrows, must then never be destroyed: the
    // process ends without destructors.
    void abandon() noexcept {
        abandoned_.store(true, std::memory_order_release);
    }
    // Joins a started thread after request_stop(); at once if none. Only
    // once it has ended (wait_ended), or it waits for the call in progress.
    void join() noexcept;
    // Moves once per cycle. Any thread.
    [[nodiscard]] std::uint64_t progress() const noexcept {
        return progress_.load(std::memory_order_relaxed);
    }
    // Cycles that ended after the next one's start (D-359): counted, never
    // caught up. Any thread.
    [[nodiscard]] std::uint64_t overruns() const noexcept {
        return overruns_.load(std::memory_order_relaxed);
    }
    // Requests served. Any thread.
    [[nodiscard]] std::uint64_t served() const noexcept {
        return served_.load(std::memory_order_relaxed);
    }
    // How `start` created the thread (D-349). Main thread, after `start`.
    [[nodiscard]] ThreadPolicy policy() const noexcept { return policy_; }
    // The loop has begun its first cycle. Any thread.
    [[nodiscard]] bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }
    // Main thread, once running(): the thread's start records (DI 11.3),
    // once: `io-helper-realtime`, and `io-helper-unnamed` if its name could
    // not be set. The helper pushes no record itself, since a log queue has
    // one producer (D-148). Nothing before running().
    void log_start(LogQueue& log) noexcept;
    // Once running(): why the thread has, or has not, SCHED_FIFO.
    [[nodiscard]] HelperRealtime realtime() const noexcept {
        return realtime_.load(std::memory_order_relaxed);
    }

private:
    void run() noexcept;
    SCADA_RT void cycle_loop() noexcept;

    Setup setup_;
    pthread_t thread_{};
    bool started_ = false;
    ThreadPolicy policy_ = ThreadPolicy::NORMAL;
    std::atomic<HalChannelState*> state_{nullptr};
    std::atomic<bool> stop_{false};
    std::atomic<bool> abandoned_{false};
    // Set by the thread as its loop ends, under `ended_mutex_`, which only
    // the thread's end and the main thread's wait take (neither is
    // real-time).
    std::mutex ended_mutex_;
    std::condition_variable ended_cv_;
    bool ended_ = false;
    std::atomic<bool> running_{false};
    std::atomic<HelperRealtime> realtime_{HelperRealtime::SCAN_NOT_REALTIME};
    std::atomic<std::uint64_t> progress_{0};
    std::atomic<std::uint64_t> overruns_{0};
    std::atomic<std::uint64_t> served_{0};
    // The start's outcome, for log_start: the priority asked for, the
    // refusal's errno, and the naming's error (0: named).
    std::atomic<int> priority_{0};
    std::atomic<int> realtime_error_{0};
    std::atomic<int> name_error_{0};
    bool logged_ = false;  // the main thread's own
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_HELPER_THREAD_H
