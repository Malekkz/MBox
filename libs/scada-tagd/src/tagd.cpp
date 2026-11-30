#include "scada/tagd/tagd.h"
#include "scada/tagd/suspend.h"

#include "late_log.h"
#include "report_log.h"
#include "wait.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/service/notify.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::tagd {

namespace {

using scada::service::Notifier;
using scada::service::NotifySettings;
using scada::tag::CheckReport;
using scada::tag::GenerationHost;
using scada::tag::TagSet;

constexpr std::string_view USAGE =
    "Usage: scada-tagd [--tag-set <file>] [--base-dir <directory>]\n"
    "                  [--retain-dir <directory>] [--retain-interval-ms <ms>]\n"
    "                  [--clock-wait-ms <ms>]\n"
    "       scada-tagd --help\n"
    "\n"
    "Creates the shared-memory tag database from the tag-set file and watches\n"
    "the liveness of every process in it. Runs until stopped.\n"
    "\n"
    "At start it reuses the current generation if the tag set is unchanged,\n"
    "so that a restart does not disturb the other services. Otherwise it\n"
    "creates the next generation and switches to it. It then checks every\n"
    "heartbeat_check_ms (from the tag-set file, 250 ms by default) which\n"
    "processes are down and which reliable queues are broken (cursor and\n"
    "write_seq out of range) or missing, and logs every change. It warns\n"
    "when the system can suspend or was suspended, which a unit must not.\n"
    "The first check of a new generation also logs each process that has\n"
    "not attached yet.\n"
    "\n"
    "Retained values: the tags marked retain are written to <owner>.bin in\n"
    "the retain directory when they changed, at most once per retain\n"
    "interval; a tag marked retain_now within 1 s of its change; all of them\n"
    "on a clean stop. A file that fails its checks is ignored and logged.\n"
    "Every 60 s, and on a clean stop, it writes .alive in the retain\n"
    "directory: when it last saw each process alive, so that a bound on\n"
    "the age of a restored value judges how long its process was down.\n"
    "\n"
    "Clock: at its first start in a boot, with the clock not synchronised,\n"
    "it waits for the clock before it creates the generation, at most\n"
    "--clock-wait-ms. If the clock is still not synchronised, it logs a\n"
    "warning and goes on: a value with an age bound from another boot is\n"
    "then restored BAD, and stays on file. SIGTERM or SIGINT during the\n"
    "wait ends it, and the program exits with 0.\n"
    "\n"
    "Generation change: the generation that was current is set to\n"
    "RETIRING. Once the process of an owner has left it, that owner's\n"
    "retained values there are written, so that its attach to the new\n"
    "generation restores them. Once every process has left, or after 30 s,\n"
    "the old generation is removed.\n"
    "\n"
    "Options:\n"
    "  --tag-set <file>        Tag-set file (JSON), as scada-conf writes it\n"
    "                          for the active version. It must hold a process\n"
    "                          named tagd whose uid is the user this program\n"
    "                          runs as. Default:\n"
    "                          /var/lib/scada/conf/active/tag-set.json\n"
    "  --base-dir <directory>  Directory of the tag database. It must exist,\n"
    "                          be owned by the user this program runs as and\n"
    "                          have mode 2750. Default: /dev/shm/scada\n"
    "  --retain-dir <directory>\n"
    "                          Directory of the retained values. It must\n"
    "                          exist, be owned by the user this program runs\n"
    "                          as and have mode 2750.\n"
    "                          Default: /var/lib/scada/retain\n"
    "  --retain-interval-ms <ms>\n"
    "                          Shortest time between two writes of the\n"
    "                          retained values of one owner, 100 to\n"
    "                          3600000. Default: 5000\n"
    "  --clock-wait-ms <ms>    Longest wait for the clock to be synchronised\n"
    "                          at the first start in a boot, 0 to 60000;\n"
    "                          0: no wait. Default: 30000\n"
    "  --help                  Show this text and exit.\n"
    "\n"
    "Signals:\n"
    "  SIGTERM, SIGINT  Write the retained values that changed, stop and exit\n"
    "                   with code 0. The generation stays. If the retained\n"
    "                   values are not on disk within 5 s (a hung fsync),\n"
    "                   log it and exit at once with code 3.\n"
    "\n"
    "Environment (set by systemd):\n"
    "  NOTIFY_SOCKET    Socket for readiness and watchdog messages.\n"
    "  WATCHDOG_USEC    Watchdog interval in microseconds; the watchdog is\n"
    "                   fed four times in it, from the loop that checks\n"
    "                   liveness.\n"
    "  WATCHDOG_PID     Process the watchdog applies to.\n"
    "\n"
    "Exit codes: 0 stopped on request, 1 error, 2 wrong arguments,\n"
    "3 stopped with retained values possibly unsaved.\n";

constexpr std::int64_t NANOSECONDS_PER_MILLISECOND = 1'000'000;
// How long a stop that cannot wait for the retain writer waits for the log
// to be delivered: with the 5-s bound of the writer, well inside the 15 s
// of TimeoutStopSec in the unit file.
constexpr std::chrono::milliseconds LOG_FLUSH_AT_EXIT{2000};
constexpr std::int64_t NANOSECONDS_PER_MICROSECOND = 1'000;

// A process writes its heartbeat at least this many times within its
// heartbeat timeout (contract, section 10.1).
constexpr std::uint32_t HEARTBEATS_PER_TIMEOUT = 3;

// The watchdog is fed this many times within its interval: often enough
// that one late round does not trip it, and no more often, so that the
// service manager is not sent a message in every round.
constexpr std::int64_t FEEDS_PER_WATCHDOG_INTERVAL = 4;

// Bytes read from the tag-set file in one call.
constexpr std::size_t READ_CHUNK = std::size_t{64} * 1024;

// Limits of --retain-interval-ms.
constexpr std::uint32_t MIN_RETAIN_INTERVAL_MS = 100;
constexpr std::uint32_t MAX_RETAIN_INTERVAL_MS = 3'600'000;

struct Options {
    std::string tag_set_path{DEFAULT_TAG_SET_PATH};
    std::string base_dir{scada::tag::DEFAULT_BASE_DIR};
    std::string retain_dir{scada::tag::DEFAULT_RETAIN_DIR_PATH};
    std::uint32_t retain_interval_ms = scada::tag::DEFAULT_RETAIN_INTERVAL_MS;
    std::uint32_t clock_wait_ms = scada::tag::DEFAULT_CLOCK_WAIT_MS;
    bool help = false;
};

// A whole number of milliseconds within the limits of --retain-interval-ms,
// or nothing.
std::optional<std::uint32_t> parse_interval(std::string_view text) noexcept {
    std::uint32_t value = 0;
    const char* const end = text.data() + text.size();
    const auto [last, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc() || last != end || value < MIN_RETAIN_INTERVAL_MS ||
        value > MAX_RETAIN_INTERVAL_MS) {
        return std::nullopt;
    }
    return value;
}

// A whole number of milliseconds from 0 to MAX_CLOCK_WAIT_MS, or nothing.
std::optional<std::uint32_t> parse_clock_wait(std::string_view text) noexcept {
    std::uint32_t value = 0;
    const char* const end = text.data() + text.size();
    const auto [last, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc() || last != end ||
        value > scada::tag::MAX_CLOCK_WAIT_MS) {
        return std::nullopt;
    }
    return value;
}

// Parses the command line. Nothing if it is not valid.
std::optional<Options> parse_options(std::span<const std::string_view> args) {
    Options options;
    bool tag_set_given = false;
    bool base_dir_given = false;
    bool retain_dir_given = false;
    bool interval_given = false;
    bool clock_wait_given = false;
    if (args.size() == 1 && args.front() == "--help") {
        options.help = true;
        return options;
    }
    // Every other option is followed by its value, which is not empty.
    constexpr std::size_t PAIR = 2;
    if (args.size() % PAIR != 0) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < args.size(); i += PAIR) {
        const std::string_view arg = args[i];
        const std::string_view value = args[i + 1];
        if (value.empty()) {
            return std::nullopt;
        }
        if (arg == "--tag-set" && !tag_set_given) {
            options.tag_set_path = value;
            tag_set_given = true;
        } else if (arg == "--base-dir" && !base_dir_given) {
            options.base_dir = value;
            base_dir_given = true;
        } else if (arg == "--retain-dir" && !retain_dir_given) {
            options.retain_dir = value;
            retain_dir_given = true;
        } else if (arg == "--retain-interval-ms" && !interval_given) {
            const std::optional<std::uint32_t> interval = parse_interval(value);
            if (!interval.has_value()) {
                return std::nullopt;
            }
            options.retain_interval_ms = *interval;
            interval_given = true;
        } else if (arg == "--clock-wait-ms" && !clock_wait_given) {
            const std::optional<std::uint32_t> wait = parse_clock_wait(value);
            if (!wait.has_value()) {
                return std::nullopt;
            }
            options.clock_wait_ms = *wait;
            clock_wait_given = true;
        } else {
            return std::nullopt;
        }
    }
    return options;
}

// Reads the whole file at `path`, which must be a regular file of at most
// MAX_TAG_SET_JSON_BYTES bytes. On an error `detail` says what failed.
Result<std::string> read_file(const std::string& path, std::string& detail) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    struct stat info {};
    if (!file.valid() || ::fstat(file.get(), &info) != 0) {
        detail = "cannot open " + path + ": " +
                 std::generic_category().message(errno);
        return Status(
            errno == ENOENT ? StatusCode::NOT_FOUND : StatusCode::IO_ERROR,
            "cannot open the tag-set file");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) >
            scada::tag::MAX_TAG_SET_JSON_BYTES) {
        detail = path + " is not a regular file of at most " +
                 std::to_string(scada::tag::MAX_TAG_SET_JSON_BYTES) + " bytes";
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the tag-set file is not usable");
    }
    std::string text;
    std::array<char, READ_CHUNK> chunk{};
    for (;;) {
        const ssize_t got = ::read(file.get(), chunk.data(), chunk.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            detail = "cannot read " + path + ": " +
                     std::generic_category().message(errno);
            return Status(StatusCode::IO_ERROR, "cannot read the tag-set file");
        }
        if (got == 0) {
            return text;
        }
        // In range: read returns at most the size of the chunk.
        text.append(chunk.data(), static_cast<std::size_t>(got));
        // The file may have grown since fstat.
        if (text.size() > scada::tag::MAX_TAG_SET_JSON_BYTES) {
            detail = path + " is too large";
            return Status(StatusCode::INVALID_ARGUMENT,
                          "the tag-set file is not usable");
        }
    }
}

// Writes what one check did with retained values and retired generations
// to the log (contract, sections 11.3 and 12).
void log_retained(Logger& logger, const CheckReport& report) {
    for (const scada::tag::RetainWrite& written : report.retain_written) {
        // DEBUG for a periodic write: it happens every few seconds on a
        // busy unit. A FINAL one belongs to a generation change.
        const std::string values = std::to_string(written.values);
        logger.log(written.final ? LogLevel::INFO : LogLevel::DEBUG,
                   written.final ? "retained values written after the owner "
                                   "left a retired generation"
                                 : "retained values written",
                   {{"OWNER", written.owner}, {"VALUES", values}});
    }
    for (const scada::tag::RetainProblem& problem : report.retain_problems) {
        log_retain_problem(logger, problem);
    }
    for (const scada::tag::RetiredGeneration& retired : report.retired) {
        const std::string generation = std::to_string(retired.generation);
        log_still_attached(logger, retired);
        log_unconsumed(logger, retired);
        if (retired.removed) {
            logger.log(retired.timed_out ? LogLevel::WARNING : LogLevel::NOTICE,
                       retired.timed_out
                           ? "retired generation removed after the timeout, "
                             "with processes still attached"
                           : "retired generation removed",
                       {{"GENERATION", generation}});
        } else if (retired.abandoned) {
            logger.log(LogLevel::ERROR,
                       "a retired generation cannot be removed; it stays "
                       "until the next boot",
                       {{"GENERATION", generation}});
        } else {
            logger.log(LogLevel::ERROR, "cannot remove a retired generation",
                       {{"GENERATION", generation}});
        }
    }
    for (const std::string& file : report.retain_files_removed) {
        logger.log(LogLevel::NOTICE,
                   "removed the retain file of an owner that is gone",
                   {{"FILE", file}});
    }
}

// Logs what a sample of the clocks showed about a system suspend (contract
// 3.4): the unit must not suspend, and a suspend makes write requests
// expire later in real time than their requesters meant.
void note_suspend(Logger& logger, SuspendWatch& watch) {
    const std::optional<SuspendFinding> finding =
        watch.observe(sample_clocks());
    if (!finding.has_value()) {
        return;
    }
    // Rounded up, so that a suspend shorter than 1 ms does not read as 0.
    const std::string suspended = std::to_string(
        (finding->suspended_ns + NANOSECONDS_PER_MILLISECOND - 1) /
        NANOSECONDS_PER_MILLISECOND);
    logger.log(LogLevel::WARNING,
               finding->at_start ? "the system was suspended since boot"
                                 : "the system was suspended",
               {{"SUSPENDED_MS", suspended}});
}

// The time between two watchdog messages, or nothing if no watchdog applies
// to this process.
std::optional<std::int64_t> feed_period_ns(
    const NotifySettings& settings) noexcept {
    if (!settings.watchdog_interval) {
        return std::nullopt;
    }
    // At least 1 ns: an interval below 4 microseconds is fed in every round.
    return std::max(std::int64_t{1}, settings.watchdog_interval->count() *
                                         NANOSECONDS_PER_MICROSECOND /
                                         FEEDS_PER_WATCHDOG_INTERVAL);
}

// The time between two rounds of the main loop: the liveness check
// interval, shortened so that the heartbeat of `proc.tagd` and the watchdog
// are written often enough.
std::int64_t loop_period_ns(const GenerationHost& host,
                            const NotifySettings& settings) noexcept {
    const std::uint32_t heartbeat_ms = std::max(
        std::uint32_t{1}, host.heartbeat_timeout_ms() / HEARTBEATS_PER_TIMEOUT);
    std::int64_t period =
        std::int64_t{std::min(host.heartbeat_check_ms(), heartbeat_ms)} *
        NANOSECONDS_PER_MILLISECOND;
    if (const std::optional<std::int64_t> feed = feed_period_ns(settings)) {
        period = std::min(period, *feed);
    }
    return period;
}

// The end of a stop at which the retain writer did not finish within its
// bound (decision D-59, point 5): the write in flight may be in a hung
// fsync, and joining the writer would wait for as long as the kernel holds
// it. The file is safe whatever happens to that write: the old one or the
// new one survives, and the next start removes the temporary file. The
// thread keeps the lock of the base directory until it leaves the kernel,
// so a restarted scada-tagd cannot become a second writer.
int stop_unsaved(Logger& logger, const RunHooks& hooks) {
    // `values unsaved at exit` is in the report of the flush, logged once,
    // with the owners concerned (review N7).
    // Best effort: what is not delivered within the bound is lost with
    // the process.
    static_cast<void>(logger.flush(LOG_FLUSH_AT_EXIT));
    if (hooks.exit_now != nullptr) {
        hooks.exit_now(EXIT_UNSAVED);
    }
    return EXIT_UNSAVED;
}

// Runs until a stop signal arrives. Returns the process exit code.
int serve(GenerationHost& host, Notifier& notifier,
          const NotifySettings& settings, const sigset_t& signals,
          Logger& logger, SuspendWatch& suspend, const RunHooks& hooks) {
    const std::int64_t period = loop_period_ns(host, settings);
    // Decision D-62: how many checks pass between two writes of one owner's
    // retain file follows from the real period of the checks.
    host.set_check_period(period);
    const std::optional<std::int64_t> feed_period = feed_period_ns(settings);
    bool feeding = true;  // the last watchdog message was sent
    std::int64_t next_feed = monotonic_ns();
    std::int64_t next = monotonic_ns();
    LateLog late_log;
    for (;;) {
        const std::int64_t now = monotonic_ns();
        // The heartbeat, the check and the watchdog share this loop, so
        // that a hung loop stops all three (contract, sections 3.4, 10.1).
        host.heartbeat(now);
        const CheckReport report = host.check(now);
        log_report(logger, report, late_log, now);
        log_retained(logger, report);
        note_suspend(logger, suspend);
        if (feed_period.has_value() && now >= next_feed) {
            const bool fed = notifier.watchdog().ok();
            if (!fed && feeding) {
                // Keep running: if feeding stays broken the service manager
                // restarts the service, which is its job. Logged once, not
                // at every attempt.
                logger.log(LogLevel::ERROR, "cannot feed the watchdog");
            }
            feeding = fed;
            next_feed = now + *feed_period;
        }

        // The next round is due one period after this one was; a round
        // that came late does not shift the ones after it, and rounds that
        // were missed are not made up. A round never comes early (D-62).
        next = std::max(next + period, monotonic_ns());
        switch (wait_until(signals, next)) {
            case Wake::CHECK_DUE:
                break;
            case Wake::STOP: {
                // Section 12: the retained values on clean shutdown.
                const CheckReport flushed = host.flush_retained();
                log_retained(logger, flushed);
                // Late heartbeats held back by the rate limit are not lost.
                log_late(logger, late_log.drain());
                host.stop();
                // Best effort: the process exits either way, and the
                // service manager sees the exit.
                static_cast<void>(notifier.stopping());
                if (flushed.retain_writer_bound_reached) {
                    return stop_unsaved(logger, hooks);
                }
                logger.log(LogLevel::NOTICE, "stopped on request");
                return EXIT_OK;
            }
            case Wake::ERROR:
                log_late(logger, late_log.drain());
                logger.log(LogLevel::CRITICAL, "waiting for signals failed");
                return EXIT_ERROR;
        }
    }
}

// Writes an error both to the log and to `err`, so that it is seen under a
// service manager and from a terminal.
void fail(Logger* logger, std::ostream& err, std::string_view what,
          const Status& status, std::string_view detail) {
    if (logger != nullptr) {
        logger->log(LogLevel::CRITICAL, what,
                    {{"STATUS", to_string(status.code())}, {"DETAIL", detail}});
    }
    err << "scada-tagd: " << what << ": " << status.message();
    if (!detail.empty()) {
        err << " (" << detail << ')';
    }
    err << '\n' << std::flush;
}

// Reads and parses the tag-set file at `path`. Returns nothing, after
// writing the reason to `err`, if it cannot. The file's text is released on
// return (#213): it can reach MAX_TAG_SET_JSON_BYTES, and nothing after the
// parse reads it.
std::optional<TagSet> load_tag_set(const std::string& path, std::ostream& err) {
    std::string detail;
    const Result<std::string> text = read_file(path, detail);
    if (!text.ok()) {
        fail(nullptr, err, "cannot read the tag set", text.status(), detail);
        return std::nullopt;
    }
    Result<TagSet> tag_set =
        scada::tag::parse_tag_set_json(text.value(), detail);
    if (!tag_set.ok()) {
        fail(nullptr, err, "the tag-set file is not valid", tag_set.status(),
             detail);
        return std::nullopt;
    }
    return std::move(tag_set).value();
}

int start(const Options& options, std::ostream& err, const RunHooks& hooks) {
    std::optional<TagSet> tag_set = load_tag_set(options.tag_set_path, err);
    if (!tag_set.has_value()) {
        return EXIT_ERROR;
    }
    std::string detail;

    const Result<NotifySettings> settings =
        scada::service::parse_notify_environment(
            scada::service::read_notify_environment(), ::getpid());
    if (!settings.ok()) {
        fail(nullptr, err, "invalid environment", settings.status(), "");
        return EXIT_ERROR;
    }

    // The signals are blocked and then collected synchronously, so no signal
    // handler and no global flag is needed. They are blocked before the
    // first thread is started: a thread inherits the mask, and a stop
    // signal delivered to a thread that has not blocked it would end the
    // process without the stop being handled.
    sigset_t signals{};
    if (::sigemptyset(&signals) != 0 || ::sigaddset(&signals, SIGTERM) != 0 ||
        ::sigaddset(&signals, SIGINT) != 0 ||
        ::pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        fail(nullptr, err, "cannot block signals",
             Status(StatusCode::INTERNAL, "the signal mask was refused"), "");
        return EXIT_ERROR;
    }

    Result<std::unique_ptr<LogSink>> sink = make_default_sink();
    if (!sink.ok()) {
        fail(nullptr, err, "cannot open the log", sink.status(), "");
        return EXIT_ERROR;
    }
    Result<Logger> logger =
        Logger::create(std::move(sink).value(), {.component = "scada-tagd"});
    if (!logger.ok()) {
        fail(nullptr, err, "cannot start the log", logger.status(), "");
        return EXIT_ERROR;
    }

    // Review of PR 209, item 6: a stop during the wait for the clock ends
    // the wait at once, not when the service manager gives up.
    const auto pause = [&signals, &hooks](std::int64_t timeout_ns) {
        if (hooks.clock_wait_pause != nullptr) {
            return hooks.clock_wait_pause(timeout_ns);
        }
        return wait_until(signals, scada::monotonic_ns() + timeout_ns) ==
               Wake::STOP;
    };
    scada::tag::HostStartFailure failure = scada::tag::HostStartFailure::NONE;
    Result<GenerationHost> host =
        GenerationHost::start(*tag_set,
                              {.base_dir = options.base_dir,
                               .tagd_uid = ::geteuid(),
                               .retain_dir = options.retain_dir,
                               .retain_interval_ms = options.retain_interval_ms,
                               .retain_file_ops = hooks.retain_file_ops,
                               .clock_wait_ms = options.clock_wait_ms,
                               .clock_wait_pause = pause},
                              detail, failure);
    // The host keeps its own copy of what it needs from the tag set, and
    // the loop below reads only the host (#213). The set is released here
    // rather than at the end of the run.
    tag_set.reset();
    if (!host.ok() && failure == scada::tag::HostStartFailure::STOPPED) {
        logger.value().log(LogLevel::NOTICE,
                           "stopped on request while waiting for the clock");
        return EXIT_OK;
    }
    if (!host.ok()) {
        if (failure == scada::tag::HostStartFailure::RETAIN_DIRECTORY) {
            log_retain_directory_unusable(logger.value(), options.retain_dir,
                                          to_string(host.status().code()),
                                          detail);
        }
        fail(&logger.value(), err, "cannot start the tag database",
             host.status(), detail);
        return EXIT_ERROR;
    }
    // Contract 3.4: the unit must not suspend. Whether the sleep targets
    // are masked cannot be seen from here. Most kernels offer sleep states
    // even when they are, so what the kernel offers is INFO, logged once;
    // a measured suspend (below, and in every round) is the WARNING.
    if (const std::string states =
            read_sleep_states(std::string(SLEEP_STATES_PATH));
        !states.empty()) {
        logger.value().log(LogLevel::INFO,
                           "the kernel offers sleep states; the unit must "
                           "not suspend",
                           {{"STATES", states}});
    }
    SuspendWatch suspend;
    note_suspend(logger.value(), suspend);
    for (const std::string& note : host.value().notes()) {
        logger.value().log(LogLevel::NOTICE, note);
    }
    log_clock_wait(logger.value(), host.value().clock_wait());
    const std::string generation = std::to_string(host.value().generation());
    logger.value().log(
        LogLevel::NOTICE,
        host.value().reused() ? "generation reused" : "generation created",
        {{"GENERATION", generation}});

    Notifier notifier(settings.value());
    if (!notifier.ready().ok()) {
        fail(&logger.value(), err,
             "cannot report readiness to the service manager",
             Status(StatusCode::IO_ERROR, "the notification was not sent"), "");
        return EXIT_ERROR;
    }
    // Best effort: the status line only helps the person looking.
    static_cast<void>(notifier.set_status_text("Generation " + generation));
    return serve(host.value(), notifier, settings.value(), signals,
                 logger.value(), suspend, hooks);
}

}  // namespace

int run(std::span<const std::string_view> args, std::ostream& out,
        std::ostream& err) {
    return run(args, out, err, RunHooks{});
}

int run(std::span<const std::string_view> args, std::ostream& out,
        std::ostream& err, const RunHooks& hooks) {
    const std::optional<Options> options = parse_options(args);
    if (!options.has_value()) {
        err << "scada-tagd: unexpected arguments\n" << USAGE;
        return EXIT_USAGE;
    }
    if (options->help) {
        out << USAGE;
        return EXIT_OK;
    }
    return start(*options, err, hooks);
}

}  // namespace scada::tagd
