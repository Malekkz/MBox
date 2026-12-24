#include "scada/driver/stop_step_process.h"

#include "running_config.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/confstore/store.h"
#include "scada/driver/driver.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"
#include "stop_step.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include <unistd.h>

namespace scada::driver {

namespace {

constexpr std::size_t LOG_RECORDS = 256;
constexpr std::chrono::milliseconds FLUSH_LIMIT{1000};

detail::StepLoad load(const Hal& hal, const StopStepSettings& settings) {
    const Result<confstore::Store> store =
        confstore::Store::open(settings.store_dir);
    if (!store.ok()) {
        detail::StepLoad out;
        out.case_name = "store_unusable";
        out.reason = "the version store cannot be opened: " +
                     std::string(store.status().message());
        return out;
    }
    const scada_attach_opts opts{
        .base_dir =
            settings.base_dir.empty() ? nullptr : settings.base_dir.c_str(),
        .retain_dir =
            settings.retain_dir.empty() ? nullptr : settings.retain_dir.c_str(),
        .tagd_uid = settings.tagd_uid};
    const DirectoryZones zones{std::string(zone_directory())};
    return detail::stop_step_load(
        store.value(), settings.process,
        detail::read_running(settings.running_dir, ::geteuid()),
        detail::look_at_generation(&opts), hal, zones);
}

}  // namespace

int run_stop_step_process(const Hal& hal, const StopStepSettings& settings,
                          const Clock& clock, Logger& logger) noexcept {
    // Without a queue the step still writes; it only cannot say so.
    std::shared_ptr<LogQueue> log;
    if (Result<std::shared_ptr<LogQueue>> made = logger.make_queue(LOG_RECORDS);
        made.ok()) {
        log = std::move(made).value();
    }
    detail::StepLoad loaded;
    try {
        loaded = load(hal, settings);
    } catch (const std::bad_alloc&) {
        loaded = detail::StepLoad{};
        loaded.case_name = "unreadable";
    }
    detail::log_step_load(loaded, log.get(), clock);
    detail::StopStepReport report;
    if (loaded.config != nullptr) {
        report = detail::run_stop_step(hal, *loaded.config, clock, log.get());
    }
    // A flush that times out loses records, never the exit status.
    (void)logger.flush(FLUSH_LIMIT);
    return detail::step_failed(loaded, report) ? EXIT_ERROR : EXIT_OK;
}

}  // namespace scada::driver
