// scada-drv-modbus: the Modbus driver process (`drv-modbus`, decision
// D-257). `main` parses the command line, wires the protocol and its
// transports into the framework's Driver and runs it; the logic is in
// libscada-drv-modbus and libscada-driver.

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/driver/check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/transport.h"
#include "scada/drv_modbus/process.h"
#include "scada/drv_modbus/protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace driver = scada::driver;
namespace modbus = scada::drv_modbus;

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
    const modbus::ModbusProtocol protocol;
    return driver::run_check(arguments, protocol, &modbus::modbus_process);
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<const char* const> args(argv,
                                            static_cast<std::size_t>(argc));
    if (const std::optional<int> checked = check_mode(args)) {
        return *checked;
    }
    // First, before the logger's thread (driver.h).
    if (!driver::block_stop_signals().ok()) {
        return driver::EXIT_ERROR;
    }
    const std::optional<modbus::ProcessOptions> options =
        modbus::parse_options(args, std::cerr);
    if (!options) {
        return driver::EXIT_USAGE;
    }
    if (options->help) {
        std::cout << modbus::usage();
        return driver::EXIT_OK;
    }
    scada::Result<std::unique_ptr<scada::LogSink>> sink =
        scada::make_default_sink();
    if (!sink.ok()) {
        return driver::EXIT_ERROR;
    }
    scada::Result<scada::Logger> logger = scada::Logger::create(
        std::move(sink).value(), {.component = "scada-drv-modbus"});
    if (!logger.ok()) {
        return driver::EXIT_ERROR;
    }
    driver::DriverSettings settings;
    settings.process = std::string(modbus::PROCESS);
    settings.store_dir = options->store_dir;
    settings.base_dir = options->base_dir;
    settings.retain_dir = options->retain_dir;
    settings.tagd_uid = options->tagd_uid;
    driver::SystemClock clock;
    const modbus::ModbusProtocol protocol;
    driver::Driver process(protocol, &modbus::make_transport, clock, settings,
                           &logger.value());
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
