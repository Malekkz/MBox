// The body of scada-drv-test's `main` (drv_test_main.cpp), shared with
// scada-drv-test-counted (drv_test_counted_main.cpp, D-240): a driver
// process of the test protocol (driver interface contract 15: "a scripted
// frame protocol over a loopback transport"), for the integration tests of
// the driver process (decision D-142). The configuration is loaded from a
// version store (`--store`, slice 8a-3b) or given on the command line;
// `--help` prints the usage. The logic is in drv_test_support.

#include "drv_test_support.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/driver/check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/transport.h"
#include "test_protocol.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

// The processes of the test protocol's executable (`scada-drv-test`): the
// one `scada-conf` names `drv-test` (13.1: the executable is chosen by the
// process's protocol).
bool test_protocol_process(std::string_view process) noexcept {
    return process == "drv-test";
}

// The check mode's exit status if the arguments ask for it, run before
// anything else: no signals, no logger, no thread (CS 13.1; D-211).
std::optional<int> check_mode(int argc, char** argv) {
    namespace driver = scada::driver;
    std::vector<std::string_view> arguments;
    arguments.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int index = 1; index < argc; ++index) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): argv is the C interface
        arguments.emplace_back(argv[index]);
    }
    if (!driver::asks_for_check(arguments)) {
        return std::nullopt;
    }
    const driver::test::TestProtocol protocol;
    return driver::run_check(arguments, protocol, &test_protocol_process);
}

// The loader's holds the options ask for, each on its FIFO.
void set_holds(scada::driver::test::DrvTestOptions& options) {
    namespace driver = scada::driver;
    if (!options.hold_fifo.empty()) {
        options.settings.load_hold = [fifo = options.hold_fifo] {
            driver::test::hold_on_fifo(fifo);
        };
    }
    if (!options.hold_written_fifo.empty()) {
        options.settings.written_hold = [fifo = options.hold_written_fifo] {
            driver::test::hold_on_fifo(fifo);
        };
    }
    if (options.unreadable_loads != 0) {
        options.settings.load_fault =
            [left = std::make_shared<std::atomic<std::uint32_t>>(
                 options.unreadable_loads)] {
                std::uint32_t now = left->load();
                while (now > 0 && !left->compare_exchange_weak(now, now - 1)) {
                }
                return now > 0;
            };
    }
    if (!options.fault_loads.empty()) {
        options.settings.load_fault = [path = options.fault_loads] {
            return driver::test::take_fault(path);
        };
    }
    if (!options.fault_starts.empty()) {
        options.settings.start_fault = [path = options.fault_starts] {
            return driver::test::take_fault(path);
        };
    }
    if (!options.gate_takes.empty()) {
        options.settings.take_gate = [path = options.gate_takes] {
            std::error_code error;
            return !std::filesystem::exists(path, error);
        };
    }
    if (!options.gate_release.empty()) {
        options.settings.release_gate = [path = options.gate_release] {
            std::error_code error;
            return !std::filesystem::exists(path, error);
        };
    }
    if (!options.gate_offers.empty()) {
        options.settings.offer_gate = [path = options.gate_offers] {
            std::error_code error;
            return !std::filesystem::exists(path, error);
        };
    }
    if (!options.hold_start_fifo.empty()) {
        options.settings.start_hold = [fifo = options.hold_start_fifo] {
            driver::test::hold_on_fifo(fifo);
        };
    }
}

}  // namespace

int scada::driver::test::drv_test_run(int argc, char** argv,
                                      void (*before_run)()) {
    namespace driver = scada::driver;
    if (const std::optional<int> checked = check_mode(argc, argv)) {
        return *checked;
    }
    // First, before the logger's thread (driver.h).
    if (!driver::block_stop_signals().ok()) {
        return driver::EXIT_ERROR;
    }
    std::optional<driver::test::DrvTestOptions> options =
        driver::test::parse_drv_test_args(
            std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
            std::cerr);
    if (!options) {
        return driver::EXIT_USAGE;
    }
    if (options->help) {
        std::cout << driver::test::drv_test_usage();
        return driver::EXIT_OK;
    }
    scada::Result<std::unique_ptr<scada::LogSink>> sink =
        scada::make_default_sink();
    if (!sink.ok()) {
        return driver::EXIT_ERROR;
    }
    std::unique_ptr<scada::LogSink> output = std::move(sink).value();
    if (options->refuse_log) {
        output = driver::test::refusing_sink(std::move(output),
                                             options->refuse_log_ms);
    }
    scada::Result<scada::Logger> logger = scada::Logger::create(
        std::move(output), {.component = "scada-drv-test"});
    if (!logger.ok()) {
        return driver::EXIT_ERROR;
    }
    driver::SystemClock clock;
    std::optional<driver::test::ThreadCheckedProtocol> checked;
    std::optional<driver::test::TestProtocol> plain;
    std::optional<driver::Driver> process;
    if (options->from_store) {
        // The compile runs on the loader thread (DI 10): the protocol is
        // not thread-checked in this mode.
        plain.emplace(options->unwritable_shapes,
                      driver::test::AllocationFaults{
                          .configure_unit = options->fail_configure_unit,
                          .plan_unit = options->fail_plan_unit},
                      options->not_run_rtu, options->held_from);
        set_holds(*options);
        const auto& named = options->named_endpoints;
        auto transports = [&named](const driver::CompiledChannel& channel,
                                   const driver::Clock& channel_clock)
            -> std::unique_ptr<driver::Transport> {
            for (const auto& [name, endpoint] : named) {
                if (name == channel.name) {
                    return driver::test::make_transport(channel, endpoint,
                                                        channel_clock);
                }
            }
            return nullptr;  // no --endpoint: the start fails
        };
        process.emplace(*plain, transports, clock, options->settings,
                        &logger.value());
    } else {
        checked.emplace(options->config);
        if (!driver::test::plan_all(options->config, *checked, std::cerr)) {
            return driver::EXIT_USAGE;
        }
        const driver::CompiledConfig& config = options->config;
        const std::vector<driver::test::Endpoint>& endpoints =
            options->endpoints;
        auto transports = [&](const driver::CompiledChannel& channel,
                              const driver::Clock& channel_clock) {
            const auto index =
                static_cast<std::size_t>(&channel - config.channels.data());
            return driver::test::make_transport(channel, endpoints.at(index),
                                                channel_clock);
        };
        process.emplace(config, *checked, transports, clock, options->settings,
                        &logger.value());
    }
    if (before_run != nullptr) {
        before_run();
    }
    const driver::RunEnd end = process->run();
    if (end == driver::RunEnd::FAILED) {
        std::cerr << "scada-drv-test: " << process->failure_detail() << "\n";
    }
    if (!process->joined()) {
        // A thread still runs and cannot be joined (coding standard 7): the
        // log is flushed, and the process ends without destroying anything.
        constexpr std::chrono::milliseconds FLUSH_LIMIT{1000};
        // A flush that times out loses only records: the exit goes on.
        (void)logger.value().flush(FLUSH_LIMIT);
        std::_Exit(driver::exit_status(end));
    }
    return driver::exit_status(end);
}
