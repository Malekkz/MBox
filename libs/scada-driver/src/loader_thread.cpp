// The loader thread (see loader_thread.h).

#include "loader_thread.h"

#include "last_served.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/confstore/store.h"
#include "scada/driver/compiled.h"
#include "scada/driver/load.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace scada::driver::detail {

Status LoaderThread::begin(LoadRequest request) noexcept {
    if (busy_) {
        return {StatusCode::FAILED_PRECONDITION, "a load is running"};
    }
    if (!thread_.joinable()) {
        try {
            thread_ = std::jthread(
                [this](const std::stop_token& stop) { serve(stop); });
        } catch (const std::system_error&) {
            return {StatusCode::UNAVAILABLE, "cannot start the loader thread"};
        }
    }
    {
        // The thread is idle: it reads `request_` and `result_` only after
        // it takes `asked_` under this lock.
        const std::scoped_lock lock(mutex_);
        request_ = std::move(request);
        result_ = LoadResult{};
        done_.store(false, std::memory_order_relaxed);
        asked_ = true;
    }
    busy_ = true;
    asked_changed_.notify_one();
    return {};
}

std::optional<LoadResult> LoaderThread::take() noexcept {
    if (!busy_ || !done_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    busy_ = false;
    // The held file is the driver's to keep or release: the loader's copy
    // must not keep it open once the load is taken (the committee on PR
    // 277; a removed version's file stayed open).
    request_.held.reset();
    return std::move(result_);
}

void LoaderThread::serve(const std::stop_token& stop) noexcept {
    // The normal scheduler, whatever its creator's: std::jthread takes no
    // attributes, so this is the thread's first statement (D-349). A
    // refusal (SCHED_IDLE that may not be left) keeps the creator's.
    (void)use_normal_scheduler();
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            // Returns false only when stopped with nothing asked.
            if (!asked_changed_.wait(lock, stop, [this] { return asked_; })) {
                return;
            }
            asked_ = false;
        }
        run();
    }
}

void LoaderThread::run() noexcept {
    try {
        result_.context.zone_directory = request_.zone_dir;
        if (request_.open_hold) {
            request_.open_hold();
        }
        Result<confstore::Store> store =
            confstore::Store::open(request_.store_dir);
        if (request_.compare_only) {
            if (store.ok() && request_.hal != nullptr) {
                const DirectoryZones zones(request_.zone_dir);
                result_.last_served = compare_last_served(
                    store.value(), request_.process, request_.running_dir,
                    CompiledConfig{}, *request_.hal, zones);
            }
        } else if (request_.fault && request_.fault()) {
            result_.loaded.outcome = LoadOutcome::UNREADABLE;
            result_.loaded.config_hash = request_.config_hash;
            result_.loaded.reason = "a file cannot be read now (test)";
        } else if (request_.held != nullptr) {
            const DirectoryZones zones(request_.zone_dir);
            result_.loaded = request_.hal != nullptr
                                 ? load_held(*request_.held, request_.process,
                                             *request_.hal, zones)
                                 : load_held(*request_.held, request_.process,
                                             *request_.protocol, zones);
            result_.context.version = result_.loaded.version;
            result_.context.zone_digest = zones.digest();
            result_.context.zone_names = zones.names();
        } else if (!store.ok()) {
            // An I/O error or no memory passes; anything else is damage
            // (D-213).
            result_.loaded.outcome =
                store.status().code() == StatusCode::IO_ERROR ||
                        store.status().code() == StatusCode::RESOURCE_EXHAUSTED
                    ? LoadOutcome::UNREADABLE
                    : LoadOutcome::DAMAGED;
            result_.loaded.config_hash = request_.config_hash;
            result_.loaded.reason = "the version store cannot be opened: " +
                                    std::string(store.status().message());
        } else {
            const DirectoryZones zones(request_.zone_dir);
            result_.loaded =
                request_.hal != nullptr
                    ? load_generation(store.value(), request_.process,
                                      request_.config_hash, *request_.hal,
                                      zones)
                    : load_generation(store.value(), request_.process,
                                      request_.config_hash, *request_.protocol,
                                      zones);
            result_.context.version = result_.loaded.version;
            result_.context.zone_digest = zones.digest();
            result_.context.zone_names = zones.names();
            if (request_.hal != nullptr && !request_.running_dir.empty() &&
                result_.loaded.config != nullptr) {
                result_.last_served = compare_last_served(
                    store.value(), request_.process, request_.running_dir,
                    *result_.loaded.config, *request_.hal, zones);
            }
        }
        if (request_.hold) {
            request_.hold();
        }
    } catch (...) {
        // Memory, or the test's hold: the load is lost, never the process.
        result_.loaded = Loaded{};
        result_.loaded.outcome = LoadOutcome::UNREADABLE;
        result_.loaded.reason = "out of memory";
    }
    done_.store(true, std::memory_order_release);
}

}  // namespace scada::driver::detail
