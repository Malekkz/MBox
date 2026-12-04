#ifndef SCADA_DRIVER_SRC_LOADER_THREAD_H
#define SCADA_DRIVER_SRC_LOADER_THREAD_H

// The loader thread of a driver process (driver interface contract 10; the
// review of 8a-3, Q6): each load of the generation's configuration, the
// first one included, runs on a thread of its own, so that the main thread
// keeps the tag heartbeat and the service manager's watchdog while the file
// is read and compiled. One load at a time; the main thread starts it and
// takes its result.

#include "scada/common/status.h"
#include "scada/driver/load.h"
#include "scada/driver/protocol.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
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
    // Borrowed; must outlive the load.
    const FrameProtocol* protocol = nullptr;
    // Called on the loader thread after the load, before its result is
    // handed over; empty: none. A test holds the load here (the review of
    // 8a-3, B2).
    std::function<void()> hold;
    // Asked on the loader thread before the load; true: the load ends
    // UNREADABLE as one whose files cannot be read now would. Empty: never.
    // For tests only (DriverSettings::load_fault).
    std::function<bool()> fault;
    // Set: the load is of this held file (`load_held`), not of the store's
    // version of `config_hash` (the recovery of a reload through the
    // detach, D-223). Shared with the main thread, which keeps it open.
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::shared_ptr<const HeldFile> held{};
};

// What a load gives: its outcome and what the start log says beside it.
struct LoadResult {
    Loaded loaded;
    LoadContext context;
};

class LoaderThread {
public:
    LoaderThread() noexcept = default;
    // Joins the thread. A Driver whose load still runs is not joined, and
    // `main` ends the process without destroying it (driver.h), so this
    // waits only for a load that has ended or is about to.
    ~LoaderThread() = default;
    LoaderThread(const LoaderThread&) = delete;
    LoaderThread& operator=(const LoaderThread&) = delete;
    LoaderThread(LoaderThread&&) = delete;
    LoaderThread& operator=(LoaderThread&&) = delete;

    // Starts one load. FAILED_PRECONDITION while a load runs or its result
    // has not been taken; UNAVAILABLE if no thread can be had. The calling
    // thread must have blocked the stop signals (DI 2.4). Main thread only.
    [[nodiscard]] Status begin(LoadRequest request) noexcept;

    // True while a load has begun and its result is not taken.
    [[nodiscard]] bool busy() const noexcept { return thread_.joinable(); }

    // The result of the load once it is done, joining the thread (bounded:
    // it has returned); nothing while it runs or when none began. Main
    // thread only.
    [[nodiscard]] std::optional<LoadResult> take() noexcept;

    // True when no thread runs any more.
    [[nodiscard]] bool joined() const noexcept {
        return !thread_.joinable() || done_.load(std::memory_order_acquire);
    }

private:
    void run() noexcept;

    LoadRequest request_;
    // Written by the thread before `done_` is stored with release; read by
    // the main thread after it loads `done_` with acquire.
    LoadResult result_;
    std::atomic<bool> done_{false};
    std::jthread thread_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_LOADER_THREAD_H
