#ifndef SCADA_DRIVER_SRC_LOADER_THREAD_H
#define SCADA_DRIVER_SRC_LOADER_THREAD_H

// The loader thread of a driver process (driver interface contract 10; the
// review of 8a-3, Q6): each load of the generation's configuration, the
// first one included, runs on the loader thread, so that the main thread
// keeps the tag heartbeat and the service manager's watchdog while the file
// is read and compiled. One load at a time; the main thread starts it and
// takes its result.
//
// One thread serves every load of the process (#329, D-263): made at the
// first `begin` and kept, idle between loads. A thread of its own for each
// load could be given another malloc arena of the C library each time, and
// the pages an earlier compile freed in its arena stayed resident, raising
// the driver's VmHWM by up to about 29 MiB at a generation change.

#include "last_served.h"
#include "scada/common/status.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/protocol.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace scada::driver::detail {

// What a load is asked for.
struct LoadRequest {
    // The version store (CS 13.2) and the process whose file is loaded.
    std::string store_dir;
    std::string process;
    // The generation's `config_hash`, lower-case hex.
    std::string config_hash;
    // The zone directory (`zone_directory()`).
    std::string zone_dir;
    // Borrowed; must outlive the load. Exactly one is set: the frame
    // protocol of a protocol driver, or the HAL of local I/O (107-c1b1).
    const FrameProtocol* protocol = nullptr;
    const Hal* hal = nullptr;
    // Called on the loader thread after the load, before its result is
    // handed over; empty: none. A test holds the load here (the review of
    // 8a-3, B2).
    std::function<void()> hold;
    // Called on the loader thread before the store is opened; empty: none.
    // For tests only (DriverSettings::load_open_hold).
    std::function<void()> open_hold;
    // Asked on the loader thread before the load; true: the load ends
    // UNREADABLE as one whose files cannot be read now would. Empty: never.
    // For tests only (DriverSettings::load_fault).
    std::function<bool()> fault;
    // Set: the load is of this held file (`load_held`), not of the store's
    // version of `config_hash` (the recovery of a reload through the
    // detach, D-223). Shared with the main thread, which keeps it open.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::shared_ptr<const HeldFile> held{};
    // Set, for local I/O: the directory of the configuration last served,
    // which a load of the store's version that succeeds is compared with
    // (`compare_last_served`, D-355).
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string running_dir{};
    // No load: the configuration last served is compared with none, for a
    // process whose active version has no file of it.
    bool compare_only = false;
};

// What a load gives: its outcome and what the start log says beside it.
struct LoadResult {
    Loaded loaded;
    LoadContext context;
    LastServed last_served;
};

class LoaderThread {
public:
    LoaderThread() noexcept = default;
    // Stops and joins the thread, which waits idle between loads. A Driver
    // whose load still runs is not joined, and `main` ends the process
    // without destroying it (driver.h), so this waits only for a thread
    // that is idle, or whose load has ended or is about to.
    ~LoaderThread() = default;
    LoaderThread(const LoaderThread&) = delete;
    LoaderThread& operator=(const LoaderThread&) = delete;
    LoaderThread(LoaderThread&&) = delete;
    LoaderThread& operator=(LoaderThread&&) = delete;

    // Starts one load, making the loader thread at the first one.
    // FAILED_PRECONDITION while a load runs or its result has not been
    // taken; UNAVAILABLE if no thread can be had. The calling thread must
    // have blocked the stop signals (DI 2.4), which the loader thread
    // inherits when it is made. Main thread only.
    [[nodiscard]] Status begin(LoadRequest request) noexcept;

    // True while a load has begun and its result is not taken.
    [[nodiscard]] bool busy() const noexcept { return busy_; }

    // The result of the load once it is done; nothing while it runs or when
    // none began. The thread stays, idle until the next `begin`. Main thread
    // only.
    [[nodiscard]] std::optional<LoadResult> take() noexcept;

    // True when no load runs: none began, or the one begun is done. The
    // thread then is idle or about to be, and the destructor's join is
    // bounded.
    [[nodiscard]] bool joined() const noexcept {
        return !busy_ || done_.load(std::memory_order_acquire);
    }

private:
    // The thread's loop: waits for a load, runs it, until it is stopped.
    void serve(const std::stop_token& stop) noexcept;
    // One load: `request_` into `result_`.
    void run() noexcept;

    LoadRequest request_;
    // Written by the thread before `done_` is stored with release; read by
    // the main thread after it loads `done_` with acquire.
    LoadResult result_;
    std::atomic<bool> done_{false};
    // Main thread only: a load has begun and its result is not taken.
    bool busy_ = false;
    // A load is asked for and not yet started; under `mutex_`. The lock
    // orders the main thread's writes of `request_` and `result_` before
    // the thread's reads of them.
    bool asked_ = false;
    std::mutex mutex_;
    std::condition_variable_any asked_changed_;
    // Last: stopped and joined before what it uses goes.
    std::jthread thread_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_LOADER_THREAD_H
