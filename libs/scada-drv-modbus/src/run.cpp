// The process drv-modbus (D-257): the body of scada-drv-modbus's main, in
// the library so that a test build can run it with a hook.

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/check.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/drv_modbus/process.h"
#include "scada/drv_modbus/protocol.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::drv_modbus {
namespace {

// The check mode's exit status if the arguments ask for it, run before
// anything else: no signals, no logger, no thread (CS 13.1; D-211).
std::optional<int> check_mode(std::span<const char* const> argv) {
    std::vector<std::string_view> arguments;
    arguments.reserve(argv.size());
    for (const char* const argument : argv.subspan(1)) {
        arguments.emplace_back(argument);
    }
    if (!driver::asks_for_check(arguments)) {
        return std::nullopt;
    }
    const ModbusProtocol protocol;
    return driver::run_check(arguments, protocol, &modbus_process);
}

}  // namespace

int run_process(std::span<const char* const> argv, void (*before_run)()) {
    if (const std::optional<int> checked = check_mode(argv)) {
        return *checked;
    }
    // First, before the logger's thread (driver.h).
    if (!driver::block_stop_signals().ok()) {
        return driver::EXIT_ERROR;
    }
    const std::optional<ProcessOptions> options =
        parse_options(argv, std::cerr);
    if (!options) {
        return driver::EXIT_USAGE;
    }
    if (options->help) {
        std::cout << usage();
        return driver::EXIT_OK;
    }
    Result<std::unique_ptr<LogSink>> sink = make_default_sink();
    if (!sink.ok()) {
        return driver::EXIT_ERROR;
    }
    Result<Logger> logger = Logger::create(std::move(sink).value(),
                                           {.component = "scada-drv-modbus"});
    if (!logger.ok()) {
        return driver::EXIT_ERROR;
    }
    record_kept_scheduler_policy(logger.value(),
                                 "driver-thread-policy-inherited");
    driver::DriverSettings settings;
    settings.process = std::string(PROCESS);
    settings.store_dir = options->store_dir;
    settings.base_dir = options->base_dir;
    settings.retain_dir = options->retain_dir;
    settings.tagd_uid = options->tagd_uid;
    driver::SystemClock clock;
    const ModbusProtocol protocol;
    driver::Driver process(protocol, &make_transport, clock, settings,
                           &logger.value());
    if (before_run != nullptr) {
        before_run();
    }
    const driver::RunEnd end = process.run();
    if (end == driver::RunEnd::FAILED) {
        std::cerr << "scada-drv-modbus: " << process.failure_detail() << "\n";
    }
    if (!process.joined()) {
        // A thread still runs and cannot be joined (coding standard 7): the
        // log is flushed, and the process ends without destroying anything.
        constexpr std::chrono::milliseconds FLUSH_LIMIT{1000};
        // A flush that times out loses only records: the exit goes on.
        (void)logger.value().flush(FLUSH_LIMIT);
        std::_Exit(driver::exit_status(end));
    }
    return driver::exit_status(end);
}

}  // namespace scada::drv_modbus
