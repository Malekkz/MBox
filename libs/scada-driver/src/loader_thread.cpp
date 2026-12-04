// The loader thread (see loader_thread.h).

#include "loader_thread.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/store.h"
#include "scada/driver/load.h"

#include <atomic>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace scada::driver::detail {

Status LoaderThread::begin(LoadRequest request) noexcept {
    if (thread_.joinable()) {
        return {StatusCode::FAILED_PRECONDITION, "a load is running"};
    }
    request_ = std::move(request);
    result_ = LoadResult{};
    done_.store(false, std::memory_order_relaxed);
    try {
        thread_ = std::jthread([this] { run(); });
    } catch (const std::system_error&) {
        return {StatusCode::UNAVAILABLE, "cannot start the loader thread"};
    }
    return {};
}

std::optional<LoadResult> LoaderThread::take() noexcept {
    if (!thread_.joinable() || !done_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    thread_.join();  // bounded: the thread has stored `done_` and returns
    // The held file is the driver's to keep or release: the loader's copy
    // must not keep it open once the load is taken (the committee on PR
    // 277; a removed version's file stayed open).
    request_.held.reset();
    return std::move(result_);
}

void LoaderThread::run() noexcept {
    try {
        result_.context.zone_directory = request_.zone_dir;
        Result<confstore::Store> store =
            confstore::Store::open(request_.store_dir);
        if (request_.fault && request_.fault()) {
            result_.loaded.outcome = LoadOutcome::UNREADABLE;
            result_.loaded.config_hash = request_.config_hash;
            result_.loaded.reason = "a file cannot be read now (test)";
        } else if (request_.held != nullptr) {
            const DirectoryZones zones(request_.zone_dir);
            result_.loaded = load_held(*request_.held, request_.process,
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
            result_.loaded = load_generation(store.value(), request_.process,
                                             request_.config_hash,
                                             *request_.protocol, zones);
            result_.context.version = result_.loaded.version;
            result_.context.zone_digest = zones.digest();
            result_.context.zone_names = zones.names();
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
