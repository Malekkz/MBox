// The process io (process.h): the body of scada-io's main, in the library
// so that a test build can run it with a hook.

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/driver/check.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/realtime_thread.h"
#include "scada/driver/stop_step_process.h"
#include "scada/io/io_hal.h"
#include "scada/io/lock_watch.h"
#include "scada/io/process.h"
#include "scada/io/sim_state.h"

#include <sys/resource.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::io {

namespace {

// RLIM_INFINITY, which the C library defines with a C-style cast.
constexpr rlim_t NO_RLIMIT = ~rlim_t{0};

// The name of a refusal's errno in the record, as `io-scan-realtime` names
// its own (DI 11.3).
[[nodiscard]] std::string errno_name(int error) {
    switch (error) {
        case ENOMEM:
            return "ENOMEM";
        case EPERM:
            return "EPERM";
        case EINVAL:
            return "EINVAL";
        default:
            break;
    }
    return "other";
}

// The memory lock of D-312, logged once: INFO when held, then the WARNING
// of D-357 if compaction can move locked pages; WARNING with the errno when
// refused, after which the process runs in the fallback mode of
// DI 2.5 and 13.1. A refusal never stops the start (reference 4.3).
void lock_memory(Logger& logger) {
    const int error = driver::lock_process_memory();
    if (error == 0) {
        logger.log(LogLevel::INFO, "memory locked",
                   {{"MESSAGE_ID", "io-memory-locked"}});
        // Only with the lock held: with nothing locked, the setting moves
        // nothing that the lock would keep (D-357).
        warn_if_locked_pages_movable(logger,
                                     std::string(COMPACT_UNEVICTABLE_ALLOWED));
        return;
    }
    logger.log(LogLevel::WARNING,
               "memory not locked: the scan runs in the fallback mode",
               {{"MESSAGE_ID", "io-memory-lock-refused"},
                {"ERRNO", errno_name(error)}});
}

// The memory scada-io has locked (VmLck of /proc/self/status, in KiB),
// or nothing if it cannot be read. Main thread only.
std::optional<std::uint64_t> locked_kib() {
    std::ifstream status("/proc/self/status");
    std::string line;
    constexpr std::string_view KEY = "VmLck:";
    while (std::getline(status, line)) {
        if (!line.starts_with(KEY)) {
            continue;
        }
        std::string_view rest = std::string_view(line).substr(KEY.size());
        rest.remove_prefix(
            std::min(rest.find_first_not_of(" \t"), rest.size()));
        std::uint64_t value = 0;
        const auto [end, error] =
            std::from_chars(rest.data(), rest.data() + rest.size(), value);
        if (error != std::errc{} || end == rest.data()) {
            return std::nullopt;
        }
        return value;
    }
    return std::nullopt;
}

// One look of the locked-memory watch (lock_watch.h; #107 107-e2b), on the
// main thread: after the lock, and each time a configuration has been
// served. The WARNING `io-memory-lock-near-limit` (DI 11.3) once per
// episode, at 75 % of RLIMIT_MEMLOCK, again only after it fell below 70 %.
void look_at_locked_memory(LockWatch& watch, Logger& logger) {
    constexpr std::uint64_t KIB = 1024;
    rlimit memory{};
    const std::optional<std::uint64_t> locked = locked_kib();
    if (!locked || ::getrlimit(RLIMIT_MEMLOCK, &memory) != 0) {
        return;
    }
    const std::uint64_t limit =
        memory.rlim_cur == NO_RLIMIT
            ? LockWatch::UNLIMITED
            : static_cast<std::uint64_t>(memory.rlim_cur);
    const std::uint64_t locked_bytes = *locked > LockWatch::UNLIMITED / KIB
                                           ? LockWatch::UNLIMITED
                                           : *locked * KIB;
    if (watch.look(locked_bytes, limit) == LockWatchEvent::NEAR_LIMIT) {
        logger.log(LogLevel::WARNING,
                   "the locked memory is near the limit of the unit",
                   {{"MESSAGE_ID", "io-memory-lock-near-limit"},
                    {"LOCKED_KIB", std::to_string(*locked)},
                    {"LIMIT_KIB", std::to_string(limit / KIB)}});
    }
}

// The descriptor limit (#107 107-e2b), raised once before the first
// configuration is admitted: the soft limit to the hard one, which the unit
// sets alike (LimitNOFILE, D-414) and a start by hand may not. A refusal is
// logged and the start goes on: `admit` judges against what remains.
void raise_files_limit(Logger& logger) {
    rlimit files{};
    if (::getrlimit(RLIMIT_NOFILE, &files) != 0 ||
        files.rlim_cur == files.rlim_max) {
        return;
    }
    files.rlim_cur = files.rlim_max;
    if (::setrlimit(RLIMIT_NOFILE, &files) != 0) {
        logger.log(LogLevel::WARNING,
                   "the soft file descriptor limit could not be raised to "
                   "the hard one",
                   {{"MESSAGE_ID", "io-files-not-raised"},
                    {"ERRNO", errno_name(errno)}});
    }
}

// The check mode's exit status if the arguments ask for it, run before
// anything else: no signals, no logger, no memory lock, no thread (CS 13.1;
// D-358). The HAL is only compiled with: `run_check` calls its
// `describe_channels`, which opens no device (DI 13.5).
std::optional<int> check_mode(std::span<const char* const> argv) {
    // Read in place: a start that is not a check allocates nothing before
    // its memory lock (the systems review of PR 561).
    if (argv.size() < 2 || argv[1] == nullptr ||
        std::string_view(argv[1]) != "--check") {
        return std::nullopt;
    }
    std::vector<std::string_view> arguments;
    arguments.reserve(argv.size());
    for (const char* const argument : argv.subspan(argv.empty() ? 0 : 1)) {
        arguments.emplace_back(argument == nullptr ? "" : argument);
    }
    const driver::SystemClock clock;
    const IoHal hal(clock, IoHal::CHECK);
    return driver::run_check(arguments, hal, &io_process);
}

// run_process without its catch: may throw std::bad_alloc or
// std::length_error from the Driver's construction and the strings.
int run_process_throwing(std::span<const char* const> argv,
                         const TestHooks& hooks) {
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
    Result<Logger> logger =
        Logger::create(std::move(sink).value(), {.component = "scada-io"});
    if (!logger.ok()) {
        return driver::EXIT_ERROR;
    }
    // Before the Driver's threads, so that every stack and heap page they
    // touch is locked as it is touched (MCL_FUTURE, MCL_ONFAULT). The
    // logger's thread, started above, is locked from here on too.
    lock_memory(logger.value());
    raise_files_limit(logger.value());
    LockWatch lock_watch;
    look_at_locked_memory(lock_watch, logger.value());
    driver::DriverSettings settings;
    settings.served = [&lock_watch, &log = logger.value()] {
        look_at_locked_memory(lock_watch, log);
    };
    settings.process = std::string(PROCESS);
    settings.store_dir = options->store_dir;
    settings.base_dir = options->base_dir;
    settings.retain_dir = options->retain_dir;
    settings.tagd_uid = options->tagd_uid;
    settings.running_dir = options->runtime_dir;
    if (hooks.scan_period_ns > 0) {
        settings.scan_period_ns = hooks.scan_period_ns;
    }
    settings.scan_retimes = hooks.scan_retimes;
    settings.clock_check_interval_ns = hooks.clock_check_interval_ns;
    settings.load_hold = hooks.load_hold;
    settings.load_open_hold = hooks.load_open_hold;
    settings.take_gate = hooks.take_gate;
    settings.local_reload_hold = hooks.local_reload_hold;
    driver::SystemClock clock;
    // Both held so that they are destroyed in the order of D-305: the HAL
    // (step 6), then the Driver, which detaches (step 7). The Driver is
    // declared first, so that an exception unwinds in that order too.
    std::optional<driver::Driver> process;
    std::optional<IoHal> hal;
    hal.emplace(clock, &logger.value());
    process.emplace(*hal, clock, settings, &logger.value());
    if (hooks.before_run != nullptr) {
        hooks.before_run();
    }
    const driver::RunEnd end = process->run();
    if (end == driver::RunEnd::FAILED) {
        std::cerr << "scada-io: " << process->failure_detail() << "\n";
    }
    if (!process->joined()) {
        // A thread still runs and cannot be joined (coding standard 7): the
        // log is flushed, and the process ends without destroying anything.
        constexpr std::chrono::milliseconds FLUSH_LIMIT{1000};
        // A flush that times out loses only records: the exit goes on.
        (void)logger.value().flush(FLUSH_LIMIT);
        std::_Exit(driver::exit_status(end));
    }
    hal.reset();
    process.reset();
    return driver::exit_status(end);
}

// run_safe_process without its catch, as run_process_throwing.
int run_safe_throwing(std::span<const char* const> argv,
                      int scheduler_refusal) {
    const std::optional<ProcessOptions> options =
        parse_options(argv, std::cerr, Program::SAFE);
    if (!options) {
        return driver::EXIT_USAGE;
    }
    if (options->help) {
        std::cout << usage(Program::SAFE);
        return driver::EXIT_OK;
    }
    Result<std::unique_ptr<LogSink>> sink = make_default_sink();
    if (!sink.ok()) {
        return driver::EXIT_ERROR;
    }
    Result<Logger> logger =
        Logger::create(std::move(sink).value(), {.component = "scada-io-safe"});
    if (!logger.ok()) {
        return driver::EXIT_ERROR;
    }
    if (scheduler_refusal != 0) {
        logger.value().log(
            LogLevel::WARNING,
            "a thread runs under the process's own scheduling policy",
            {{"MESSAGE_ID", "driver-thread-policy-inherited"},
             {"THREAD", "main"},
             {"REASON", "the normal scheduler was refused"},
             {"ERRNO", errno_name(scheduler_refusal)}});
    }
    const driver::SystemClock clock;
    const IoHal hal(clock, &logger.value(), sim::SimWriter::SAFE);
    return driver::run_stop_step_process(hal,
                                         {.process = std::string(PROCESS),
                                          .store_dir = options->store_dir,
                                          .running_dir = options->runtime_dir,
                                          .base_dir = options->base_dir,
                                          .retain_dir = options->retain_dir,
                                          .tagd_uid = options->tagd_uid},
                                         clock, logger.value());
}

}  // namespace

int run_safe_process(std::span<const char* const> argv,
                     int scheduler_refusal) noexcept {
    try {
        return run_safe_throwing(argv, scheduler_refusal);
    } catch (const std::bad_alloc&) {
        return driver::EXIT_ERROR;
    } catch (const std::length_error&) {
        return driver::EXIT_ERROR;
    }
}

int run_process(std::span<const char* const> argv,
                const TestHooks& hooks) noexcept {
    // No exception leaves the library (coding standard): memory that runs
    // out before the run is a failed start. What was made is destroyed on
    // the way out, the HAL before the Driver.
    try {
        return run_process_throwing(argv, hooks);
    } catch (const std::bad_alloc&) {
        return driver::EXIT_ERROR;
    } catch (const std::length_error&) {
        return driver::EXIT_ERROR;
    }
}

}  // namespace scada::io
