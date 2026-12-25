#include "scada/tagd/tagd.h"
#include "scada/common/thread_policy.h"
#include "scada/tagd/suspend.h"

#include "active_follower.h"
#include "failing_wait.h"
#include "late_log.h"
#include "refused_record.h"
#include "report_log.h"
#include "wait.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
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
#include <functional>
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
    "Usage: scada-tagd [--store <directory> | --tag-set <file>]\n"
    "                  [--base-dir <directory>] [--run-dir <directory>]\n"
    "                  [--retain-dir <directory>] [--retain-interval-ms <ms>]\n"
    "                  [--clock-wait-ms <ms>]\n"
    "       scada-tagd --help\n"
    "\n"
    "Creates the shared-memory tag database from the tag set and watches\n"
    "the liveness of every process in it. Runs until stopped.\n"
    "\n"
    "Tag set: the tag-set.json of the version that the link active of the\n"
    "version store names. If there is no active yet, it reports readiness\n"
    "with that as its status, waits for one and builds from the first it\n"
    "sees; a store or tag set that cannot be read is waited on the same way,\n"
    "looked at again every 5 s and logged again every 10 min while it lasts.\n"
    "It then follows active (an inotify\n"
    "watch of the store, and a look every 5 s). A new version with the same\n"
    "tag set (a reload, or a switch back to the version it runs) is reported\n"
    "at once: its config_id in sys.proc.tagd.config_id, with\n"
    "sys.proc.tagd.config_state 1. A new tag set builds the next\n"
    "generation while the old one runs; the old one is retired and its\n"
    "processes move to the new one. If that tag set cannot be built (it is\n"
    "not valid, does not match the version's config_hash, or does not fit\n"
    "in shared memory), or the change fails, the old generation is kept and\n"
    "the new config_id is reported with config_state 2. If the tag set of\n"
    "active cannot be built and there is no generation, it writes\n"
    "refused.json in the run directory for scada-conf, reports readiness and\n"
    "waits for the next version; the record is removed before every build.\n"
    "With --tag-set it builds from that file instead, follows no store,\n"
    "reports no config_id and writes no refusal record.\n"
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
    "  --store <directory>     Version store of scada-conf. The tag set of\n"
    "                          each version must hold a process named tagd\n"
    "                          whose uid is the user this program runs as.\n"
    "                          Default: /var/lib/scada/conf\n"
    "  --tag-set <file>        Tag-set file (JSON) to build from instead of\n"
    "                          the store, with the same rule for tagd. Not\n"
    "                          with --store.\n"
    "  --base-dir <directory>  Directory of the tag database. It must exist,\n"
    "                          be owned by the user this program runs as and\n"
    "                          have mode 2750. Default: /dev/shm/scada\n"
    "  --run-dir <directory>   Directory of the refusal record refused.json.\n"
    "                          It must exist. Default: /run/scada/tagd\n"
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
    // Set with --tag-set: build from this file, follow no store (D-227).
    std::optional<std::string> tag_set_path;
    std::string store_dir{DEFAULT_STORE_DIR};
    std::string run_dir{RUN_DIR};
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

// The options already given, each of which may appear once.
struct Given {
    bool store = false;
    bool tag_set = false;
    bool run_dir = false;
    bool base_dir = false;
    bool retain_dir = false;
    bool interval = false;
    bool clock_wait = false;
};

// Sets `target` to `value` the first time; false the second time.
bool take_once(bool& given, std::string& target, std::string_view value) {
    if (given) {
        return false;
    }
    target = value;
    given = true;
    return true;
}

// Takes the option `arg` with its `value` into `options`. False if `arg` is
// unknown, repeated or has a value out of its limits.
bool take_option(Options& options, Given& given, std::string_view arg,
                 std::string_view value) {
    if (arg == "--store") {
        return take_once(given.store, options.store_dir, value);
    }
    if (arg == "--tag-set") {
        if (given.tag_set) {
            return false;
        }
        options.tag_set_path = std::string(value);
        given.tag_set = true;
        return true;
    }
    if (arg == "--run-dir") {
        return take_once(given.run_dir, options.run_dir, value);
    }
    if (arg == "--base-dir") {
        return take_once(given.base_dir, options.base_dir, value);
    }
    if (arg == "--retain-dir") {
        return take_once(given.retain_dir, options.retain_dir, value);
    }
    if (arg == "--retain-interval-ms" && !given.interval) {
        const std::optional<std::uint32_t> interval = parse_interval(value);
        options.retain_interval_ms = interval.value_or(0);
        given.interval = true;
        return interval.has_value();
    }
    if (arg == "--clock-wait-ms" && !given.clock_wait) {
        const std::optional<std::uint32_t> wait = parse_clock_wait(value);
        options.clock_wait_ms = wait.value_or(0);
        given.clock_wait = true;
        return wait.has_value();
    }
    return false;
}

// Parses the command line. Nothing if it is not valid.
std::optional<Options> parse_options(std::span<const std::string_view> args) {
    Options options;
    if (args.size() == 1 && args.front() == "--help") {
        options.help = true;
        return options;
    }
    // Every other option is followed by its value, which is not empty.
    constexpr std::size_t PAIR = 2;
    if (args.size() % PAIR != 0) {
        return std::nullopt;
    }
    Given given;
    for (std::size_t i = 0; i < args.size(); i += PAIR) {
        const std::string_view value = args[i + 1];
        if (value.empty() || !take_option(options, given, args[i], value)) {
            return std::nullopt;
        }
    }
    // One source of the tag set.
    if (given.store && given.tag_set) {
        return std::nullopt;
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
        log_retired(logger, retired);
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

// What the main loop needs to follow `active` (13.5, D-227).
struct Following {
    ActiveFollower follower;
    // The running generation's `config_hash`, 64 lower-case hexadecimal
    // digits.
    std::string generation_hash;
    // The last problem logged, so that a damaged `active` is logged once,
    // not at every 5 s look.
    std::string last_problem;
    // The last reason a tag-set.json could not be read, logged once.
    std::string last_unreadable;
};

std::optional<TagSet> tag_set_of(const confstore::Version& version,
                                 std::string& reason, bool& unreadable);

// Writes the version's `config_id` with `config_state` 1 to scada-tagd's
// own tags (12.5, D-232): the report of a generation built from it, of a
// reload, and of a switch back to the version it runs.
void report_config(GenerationHost& host, const confstore::Meta& meta,
                   Logger& logger) {
    const std::string version = std::to_string(meta.version);
    const std::optional<std::uint64_t> tag = config_id_tag(meta.config_id);
    if (!tag.has_value()) {
        logger.log(LogLevel::ERROR,
                   "the version's config_id is not a digest; nothing is "
                   "reported",
                   {{"VERSION", version}});
        return;
    }
    const Status written = host.set_config(*tag, 1);
    if (!written.ok()) {
        logger.log(LogLevel::ERROR, "cannot report the configuration",
                   {{"VERSION", version},
                    {"STATUS", to_string(written.code())},
                    {"DETAIL", written.message()}});
        return;
    }
    logger.log(LogLevel::NOTICE, "configuration reported",
               {{"VERSION", version}, {"CONFIG_ID", meta.config_id}});
}

// Logs a problem with `active` once, until another one comes or it is
// gone.
void note_problem(Logger& logger, std::string& last, std::string detail) {
    if (detail == last) {
        return;
    }
    logger.log(LogLevel::WARNING,
               "cannot read the version that active names; looking again",
               {{"DETAIL", detail}});
    last = std::move(detail);
}

// Logs a watch of the store lost or set up again, once per change.
void note_watch(ActiveFollower& follower, Logger& logger) {
    switch (follower.take_watch_news()) {
        case WatchNews::NONE:
            return;
        case WatchNews::LOST:
            logger.log(LogLevel::WARNING,
                       "the version store is no longer watched; active is "
                       "looked at every 5 s");
            return;
        case WatchNews::RESTORED:
            logger.log(LogLevel::NOTICE, "the version store is watched again");
            return;
    }
}

// How a generation change while a generation runs ended (13.5 G2, D-228).
enum class Changed : std::uint8_t {
    CHANGED,     // the new generation runs and its config_id is reported
    KEPT,        // refused or failed: the old generation runs; state 2
    UNREADABLE,  // tag-set.json cannot be read: looked at again later
};

// Writes the `config_id` of `meta` with `config_state` 2 to scada-tagd's
// own tags in the generation it keeps (13.5: G2 refused), by the writer
// rule of #289: `scada-conf` then switches `active` back.
void report_refused(GenerationHost& host, const confstore::Meta& meta,
                    Logger& logger) {
    const std::optional<std::uint64_t> tag = config_id_tag(meta.config_id);
    if (!tag.has_value()) {
        logger.log(LogLevel::ERROR,
                   "the version's config_id is not a digest; nothing is "
                   "reported",
                   {{"VERSION", std::to_string(meta.version)}});
        return;
    }
    if (const Status written = host.set_config(*tag, 2); !written.ok()) {
        logger.log(LogLevel::ERROR, "cannot report the refusal",
                   {{"VERSION", std::to_string(meta.version)},
                    {"STATUS", to_string(written.code())},
                    {"DETAIL", written.message()}});
    }
}

// G2 while a generation runs (13.5, D-228): the tag set of `version` is
// read and checked, and the host changes to its generation. A tag set that
// does not build is refused; any other failure of the change is a fault of
// the unit, and the generation is kept all the same (the lead's ruling):
// either way the old generation runs on and the version's config_id is
// reported with state 2.
Changed change_generation(GenerationHost& host, Following& following,
                          const confstore::Version& version, Logger& logger) {
    const std::string number = std::to_string(version.number);
    std::string reason;
    bool unreadable = false;
    std::optional<TagSet> tag_set = tag_set_of(version, reason, unreadable);
    if (!tag_set.has_value() && unreadable) {
        if (reason != following.last_unreadable) {
            logger.log(LogLevel::ERROR,
                       "the tag set of the active version cannot be read; "
                       "looking again in 5 s",
                       {{"VERSION", number}, {"DETAIL", reason}});
            following.last_unreadable = reason;
        }
        return Changed::UNREADABLE;
    }
    following.last_unreadable.clear();
    std::string_view what =
        "the tag set of the active version is refused; the generation is "
        "kept";
    std::string_view message_id = MESSAGE_ID_GENERATION_CHANGE_REFUSED;
    if (tag_set.has_value()) {
        std::string detail;
        const Status changed = host.change(*tag_set, detail);
        tag_set.reset();  // #213: the host keeps what it needs
        if (changed.ok()) {
            for (const std::string& note : host.notes()) {
                logger.log(LogLevel::NOTICE, note);
            }
            logger.log(LogLevel::NOTICE, "generation changed",
                       {{"GENERATION", std::to_string(host.generation())},
                        {"VERSION", number}});
            following.generation_hash = version.meta.config_hash;
            report_config(host, version.meta, logger);
            return Changed::CHANGED;
        }
        reason = std::string(changed.message()) + ": " + detail;
        if (changed.code() != StatusCode::INVALID_ARGUMENT &&
            changed.code() != StatusCode::RESOURCE_EXHAUSTED) {
            what = "the generation change failed; the generation is kept";
            message_id = MESSAGE_ID_GENERATION_CHANGE_FAILED;
        }
    }
    // The state first, then the line: whoever reads the line finds the
    // refusal already reported, as with "configuration reported".
    report_refused(host, version.meta, logger);
    logger.log(LogLevel::ERROR, what,
               {{"VERSION", number},
                {"REASON", reason},
                {"MESSAGE_ID", std::string(message_id)}});
    return Changed::KEPT;
}

// One look at `active` from the main loop (13.5, D-227, D-228). True when
// the generation changed.
bool follow_active(GenerationHost& host, Following& following, Logger& logger,
                   std::int64_t now) {
    std::string detail;
    Result<std::optional<confstore::Version>> seen =
        following.follower.poll(now, detail);
    note_watch(following.follower, logger);
    if (!seen.ok()) {
        note_problem(logger, following.last_problem, std::move(detail));
        return false;
    }
    const std::optional<confstore::Version>& found = seen.value();
    if (!found.has_value()) {
        return false;
    }
    following.last_problem.clear();
    const confstore::Version& version = *found;
    const ActiveDecision decision =
        decide_change(version.meta, following.generation_hash);
    bool changed = false;
    switch (decision.change) {
        case ActiveChange::RELOAD:
            report_config(host, version.meta, logger);
            break;
        case ActiveChange::GENERATION_CHANGE:
            switch (change_generation(host, following, version, logger)) {
                case Changed::CHANGED:
                    changed = true;
                    break;
                case Changed::KEPT:
                    break;
                case Changed::UNREADABLE:
                    // Not handled: the next 5 s look gives it again.
                    return false;
            }
            break;
        case ActiveChange::BAD_CONFIG_ID:
            logger.log(LogLevel::ERROR,
                       "the version's config_id is not a digest; nothing is "
                       "reported",
                       {{"VERSION", std::to_string(version.number)}});
            break;
    }
    following.follower.handled(version.number);
    return changed;
}

// Runs until a stop signal arrives. Returns the process exit code.
// `following` is null when the tag set came from a file.
int serve(GenerationHost& host, Notifier& notifier,
          const NotifySettings& settings, const sigset_t& signals,
          Logger& logger, SuspendWatch& suspend, const RunHooks& hooks,
          Following* following) {
    std::int64_t period = loop_period_ns(host, settings);
    // Decision D-62: how many checks pass between two writes of one owner's
    // retain file follows from the real period of the checks.
    host.set_check_period(period);
    const std::optional<std::int64_t> feed_period = feed_period_ns(settings);
    bool feeding = true;  // the last watchdog message was sent
    std::int64_t next_feed = monotonic_ns();
    std::int64_t next = monotonic_ns();
    LateLog late_log;
    WatchFailuresLogged watch_failures;
    for (;;) {
        const std::int64_t now = monotonic_ns();
        // The heartbeat, the check and the watchdog share this loop, so
        // that a hung loop stops all three (contract, sections 3.4, 10.1).
        host.heartbeat(now);
        const CheckReport report = host.check(now);
        log_report(logger, report, late_log, now);
        log_watch_failures(logger, report, host.generation(), watch_failures);
        log_retained(logger, report);
        note_suspend(logger, suspend);
        if (following != nullptr &&
            follow_active(host, *following, logger, now)) {
            // The new tag set may have another check interval (D-62).
            period = loop_period_ns(host, settings);
            host.set_check_period(period);
        }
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
                log_watch_failures(logger, flushed, host.generation(),
                                   watch_failures);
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

// What both starts need before the tag set: the service manager's
// settings, the blocked stop signals and the log.
struct Startup {
    NotifySettings settings;
    sigset_t signals{};
    Logger logger;
};

// Prepares a start. Nothing, after writing the reason to `err`, if the
// environment, the signal mask or the log is not usable.
std::optional<Startup> prepare(std::ostream& err) {
    const Result<NotifySettings> settings =
        scada::service::parse_notify_environment(
            scada::service::read_notify_environment(), ::getpid());
    if (!settings.ok()) {
        fail(nullptr, err, "invalid environment", settings.status(), "");
        return std::nullopt;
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
        return std::nullopt;
    }

    Result<std::unique_ptr<LogSink>> sink = make_default_sink();
    if (!sink.ok()) {
        fail(nullptr, err, "cannot open the log", sink.status(), "");
        return std::nullopt;
    }
    Result<Logger> logger =
        Logger::create(std::move(sink).value(), {.component = "scada-tagd"});
    if (!logger.ok()) {
        fail(nullptr, err, "cannot start the log", logger.status(), "");
        return std::nullopt;
    }
    record_kept_scheduler_policy(logger.value(),
                                 "tagd-thread-policy-inherited");
    return Startup{.settings = settings.value(),
                   .signals = signals,
                   .logger = std::move(logger).value()};
}

// The host's options from the command line.
scada::tag::HostOptions host_options(const Options& options,
                                     const RunHooks& hooks,
                                     std::function<bool(std::int64_t)> pause) {
    return {.base_dir = options.base_dir,
            .tagd_uid = ::geteuid(),
            .retain_dir = options.retain_dir,
            .retain_interval_ms = options.retain_interval_ms,
            .retain_file_ops = hooks.retain_file_ops,
            .clock_wait_ms = options.clock_wait_ms,
            .clock_wait_pause = std::move(pause)};
}

// The pause between two looks at the clock while the host waits for it.
// Review of PR 209, item 6: a stop during the wait ends the wait at once,
// not when the service manager gives up.
std::function<bool(std::int64_t)> clock_pause(const sigset_t& signals,
                                              const RunHooks& hooks) {
    return [&signals, &hooks](std::int64_t timeout_ns) {
        if (hooks.clock_wait_pause != nullptr) {
            return hooks.clock_wait_pause(timeout_ns);
        }
        return wait_until(signals, scada::monotonic_ns() + timeout_ns) ==
               Wake::STOP;
    };
}

// Logs what the start of `host` found: what the kernel offers for sleep,
// a suspend since boot, the host's notes, the wait for the clock and the
// generation.
void announce(Logger& logger, const GenerationHost& host,
              SuspendWatch& suspend) {
    // Contract 3.4: the unit must not suspend. Whether the sleep targets
    // are masked cannot be seen from here. Most kernels offer sleep states
    // even when they are, so what the kernel offers is INFO, logged once;
    // a measured suspend (below, and in every round) is the WARNING.
    if (const std::string states =
            read_sleep_states(std::string(SLEEP_STATES_PATH));
        !states.empty()) {
        logger.log(LogLevel::INFO,
                   "the kernel offers sleep states; the unit must not "
                   "suspend",
                   {{"STATES", states}});
    }
    note_suspend(logger, suspend);
    for (const std::string& note : host.notes()) {
        logger.log(LogLevel::NOTICE, note);
    }
    log_clock_wait(logger, host.clock_wait());
    logger.log(LogLevel::NOTICE,
               host.reused() ? "generation reused" : "generation created",
               {{"GENERATION", std::to_string(host.generation())}});
}

// Reports readiness once. False, after logging it, if the message cannot
// be sent.
bool report_ready(Notifier& notifier, Logger& logger, std::ostream& err,
                  bool& ready, const std::string& status_text) {
    if (!ready) {
        if (!notifier.ready().ok()) {
            fail(&logger, err, "cannot report readiness to the service manager",
                 Status(StatusCode::IO_ERROR, "the notification was not sent"),
                 "");
            return false;
        }
        ready = true;
    }
    // Best effort: the status line only helps the person looking.
    static_cast<void>(notifier.set_status_text(status_text));
    return true;
}

// The start with a host that failed: a stop during the wait for the clock,
// or an error. Returns the exit code.
int start_failed(Logger& logger, std::ostream& err, const Options& options,
                 const Status& status, scada::tag::HostStartFailure failure,
                 const std::string& detail) {
    if (failure == scada::tag::HostStartFailure::STOPPED) {
        logger.log(LogLevel::NOTICE,
                   "stopped on request while waiting for the clock");
        return EXIT_OK;
    }
    if (failure == scada::tag::HostStartFailure::RETAIN_DIRECTORY) {
        log_retain_directory_unusable(logger, options.retain_dir,
                                      to_string(status.code()), detail);
    }
    fail(&logger, err, "cannot start the tag database", status, detail);
    return EXIT_ERROR;
}

// The start from a tag-set file (--tag-set): no store, no reports, no
// refusal record.
int start_from_file(const Options& options, const std::string& tag_set_path,
                    std::ostream& err, const RunHooks& hooks,
                    Startup& startup) {
    std::optional<TagSet> tag_set = load_tag_set(tag_set_path, err);
    if (!tag_set.has_value()) {
        return EXIT_ERROR;
    }
    Logger& logger = startup.logger;
    std::string detail;
    scada::tag::HostStartFailure failure = scada::tag::HostStartFailure::NONE;
    Result<GenerationHost> host = GenerationHost::start(
        *tag_set,
        host_options(options, hooks, clock_pause(startup.signals, hooks)),
        detail, failure);
    // The host keeps its own copy of what it needs from the tag set, and
    // the loop below reads only the host (#213). The set is released here
    // rather than at the end of the run.
    tag_set.reset();
    if (!host.ok()) {
        return start_failed(logger, err, options, host.status(), failure,
                            detail);
    }
    SuspendWatch suspend;
    announce(logger, host.value(), suspend);
    Notifier notifier(startup.settings);
    bool ready = false;
    if (!report_ready(
            notifier, logger, err, ready,
            "Generation " + std::to_string(host.value().generation()))) {
        return EXIT_ERROR;
    }
    return serve(host.value(), notifier, startup.settings, startup.signals,
                 logger, suspend, hooks, nullptr);
}

// The text of a config hash, as meta.json carries it.
std::string hex_of(const scada::tag::ConfigHash& hash) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4;
    constexpr unsigned LOW = 0x0FU;
    std::string text;
    text.reserve(hash.size() * 2);
    for (const std::uint8_t byte : hash) {
        text.push_back(DIGITS[byte >> NIBBLE]);
        text.push_back(DIGITS[byte & LOW]);
    }
    return text;
}

// The tag set of `version`, with G2's checks (13.5): its tag-set.json read
// through the version's directory, parsed, valid, and with the version's
// config_hash. Nothing, with `reason`, if any of that fails; `unreadable`
// is then true when the file could not be read at all (an I/O or
// permission error, or not a regular file), which is no refusal: the tag
// set was never judged (D-227, the committee on PR 310; as #301). A file
// over the bound of a tag set is read far enough to be refused.
std::optional<TagSet> tag_set_of(const confstore::Version& version,
                                 std::string& reason, bool& unreadable) {
    unreadable = false;
    const Result<std::string> text = confstore::read_file_at(
        version.dir.get(), std::string(confstore::TAG_SET_FILE),
        scada::tag::MAX_TAG_SET_JSON_BYTES);
    if (!text.ok()) {
        reason = "tag-set.json cannot be read: " +
                 std::string(text.status().message());
        unreadable = text.status().code() != StatusCode::OUT_OF_RANGE;
        return std::nullopt;
    }
    std::string detail;
    Result<TagSet> parsed =
        scada::tag::parse_tag_set_json(text.value(), detail);
    if (!parsed.ok()) {
        reason = "tag-set.json is not valid: " + detail;
        return std::nullopt;
    }
    const Result<scada::tag::ConfigHash> hash =
        scada::tag::config_hash(parsed.value(), detail);
    if (!hash.ok()) {
        reason = "the tag set is not valid: " + detail;
        return std::nullopt;
    }
    if (hex_of(hash.value()) != version.meta.config_hash) {
        reason = "the hash of tag-set.json is not the version's config_hash";
        return std::nullopt;
    }
    return std::move(parsed).value();
}

// Records that the tag set of `version` is refused with no generation to
// keep (13.5), in `refused.json` of the run directory open as `run_dir`.
// The record is written before anything is logged, so that whoever reads
// a line about the refusal finds the record already there.
void record_refusal(int run_dir, const confstore::Version& version,
                    const std::string& reason, Logger& logger) {
    std::string detail;
    const Result<std::string> boot_id =
        read_boot_id(std::string(BOOT_ID_PATH), detail);
    Status written = boot_id.status();
    if (boot_id.ok()) {
        const Refusal refusal{
            .config_hash = version.meta.config_hash,
            .boot_id = boot_id.value(),
            .time_ms = scada::realtime_ns() / NANOSECONDS_PER_MILLISECOND,
            .reason = reason};
        written = write_refusal(run_dir, refusal, detail);
    }
    logger.log(
        LogLevel::ERROR,
        "the tag set of the active version is refused; there is no "
        "generation",
        {{"VERSION", std::to_string(version.number)}, {"REASON", reason}});
    if (!written.ok()) {
        logger.log(LogLevel::ERROR, "cannot record the refusal",
                   {{"DETAIL", detail}});
        return;
    }
    logger.log(LogLevel::NOTICE, "refusal recorded",
               {{"FILE", std::string(REFUSED_NAME)}});
}

// How a build from a version ended.
enum class Built : std::uint8_t {
    GENERATION,  // `host` holds it
    REFUSED,     // the tag set does not build; the refusal is recorded
    UNREADABLE,  // tag-set.json cannot be read; nothing recorded
    STOPPED,     // a stop came during the wait for the clock
    FAILED,      // the unit is at fault; logged
};

struct BuildResult {
    Built built = Built::FAILED;
    std::optional<GenerationHost> host;
};

// Builds the generation of `version`'s tag set (13.5). The refusal record
// is removed before the build, so that it never outlives the refusal it
// reports; a tag set that does not build is recorded as refused. A
// tag-set.json that cannot be read is logged, once while the reason stays
// `last_unreadable`, and nothing is recorded.
BuildResult build_from(const confstore::Version& version,
                       const scada::tag::HostOptions& options, int run_dir,
                       Logger& logger, std::ostream& err,
                       const Options& command, std::string& last_unreadable) {
    std::string reason;
    bool unreadable = false;
    std::optional<TagSet> tag_set = tag_set_of(version, reason, unreadable);
    if (!tag_set.has_value() && unreadable) {
        if (reason != last_unreadable) {
            logger.log(LogLevel::ERROR,
                       "the tag set of the active version cannot be read; "
                       "looking again in 5 s",
                       {{"VERSION", std::to_string(version.number)},
                        {"DETAIL", reason}});
            last_unreadable = reason;
        }
        return {.built = Built::UNREADABLE, .host = std::nullopt};
    }
    last_unreadable.clear();
    if (!tag_set.has_value()) {
        record_refusal(run_dir, version, reason, logger);
        return {.built = Built::REFUSED, .host = std::nullopt};
    }
    std::string detail;
    if (const Status removed = remove_refusal(run_dir, detail); !removed.ok()) {
        logger.log(LogLevel::ERROR, "cannot remove the refusal record",
                   {{"DETAIL", detail}});
    }
    scada::tag::HostStartFailure failure = scada::tag::HostStartFailure::NONE;
    Result<GenerationHost> host =
        GenerationHost::start(*tag_set, options, detail, failure);
    tag_set.reset();  // #213: the host keeps what it needs
    if (host.ok()) {
        return {.built = Built::GENERATION, .host = std::move(host).value()};
    }
    const StatusCode code = host.status().code();
    // The tag set itself is at fault: refused by the host (the process
    // tagd), or too large for the shared memory (contract 14, 3.4).
    if (failure == scada::tag::HostStartFailure::OTHER &&
        (code == StatusCode::INVALID_ARGUMENT ||
         code == StatusCode::RESOURCE_EXHAUSTED)) {
        record_refusal(run_dir, version,
                       std::string(host.status().message()) + ": " + detail,
                       logger);
        return {.built = Built::REFUSED, .host = std::nullopt};
    }
    const int exit_code =
        start_failed(logger, err, command, host.status(), failure, detail);
    return {.built = exit_code == EXIT_OK ? Built::STOPPED : Built::FAILED,
            .host = std::nullopt};
}

// The start's wait for a usable version (D-321): readiness, the status
// shown and the episode of a wait that keeps failing. Borrows the notifier,
// the log and the error stream for its life.
class StartWait {
public:
    StartWait(Notifier& notifier, Logger& logger, std::ostream& err,
              std::int64_t warning_period_ns)
        : notifier_(&notifier),
          logger_(&logger),
          err_(&err),
          failing_(warning_period_ns) {}

    [[nodiscard]] Notifier& notifier() noexcept { return *notifier_; }

    // Reports readiness, once, and `text` as the status when it changed.
    // False, after logging it, if readiness cannot be reported.
    bool show(std::string text) {
        if (ready_ && text == status_) {
            return true;
        }
        if (!report_ready(*notifier_, *logger_, *err_, ready_, text)) {
            return false;
        }
        status_ = std::move(text);
        return true;
    }

    // A look of the wait failed for `reason`: counted, and the WARNING
    // logged when it is due. The first failure's own record is the
    // caller's.
    void failed(std::string reason) {
        const std::optional<detail::FailingFields> due =
            failing_.failed(std::move(reason), monotonic_ns(),
                            scada::realtime_ns() / NANOSECONDS_PER_MICROSECOND);
        if (!due.has_value()) {
            return;
        }
        logger_->log(LogLevel::WARNING,
                     "the wait for a usable version keeps failing",
                     {{"REASON", due->reason},
                      {"COUNT", std::to_string(due->count)},
                      {"FIRST_TIME_US", std::to_string(due->first_time_us)},
                      {"MESSAGE_ID", MESSAGE_ID_WAIT_FAILING}});
    }

    // The wait stopped failing with `outcome` (`built`, `refused` or
    // `no_active`): the NOTICE if a WARNING was logged in the episode.
    void ended(std::string_view outcome) {
        const std::optional<detail::FailingFields> fields = failing_.ended();
        if (!fields.has_value()) {
            return;
        }
        logger_->log(LogLevel::NOTICE,
                     "the wait for a usable version no longer fails",
                     {{"OUTCOME", std::string(outcome)},
                      {"COUNT", std::to_string(fields->count)},
                      {"FIRST_TIME_US", std::to_string(fields->first_time_us)},
                      {"MESSAGE_ID", MESSAGE_ID_WAIT_FAILING_ENDED}});
    }

    // A round of the wait that gave no version: the store could not be
    // read (`failed_look`, with `detail`), or the follower looked and found
    // no `active`, which shows `idle_status` if it is not empty. False if
    // readiness cannot be reported.
    bool no_version(const ActiveFollower& follower, bool failed_look,
                    std::string detail, std::string& last_problem,
                    std::string_view idle_status) {
        if (failed_look) {
            if (!show("The version store cannot be read: " + detail +
                      "; looking again")) {
                return false;
            }
            failed(detail);
            note_problem(*logger_, last_problem, std::move(detail));
            return true;
        }
        if (!follower.saw_no_active()) {
            return true;
        }
        ended("no_active");
        return idle_status.empty() || show(std::string(idle_status));
    }

private:
    Notifier* notifier_;
    Logger* logger_;
    std::ostream* err_;
    detail::FailingWait failing_;
    bool ready_ = false;
    std::string status_;  // the status text last sent
};

// How the wait for a version ended.
enum class Waited : std::uint8_t { VERSION, STOP, ERROR };

// The rounds of the wait for a version: as often as the liveness checks
// by default, so that a version is taken soon after its event.
constexpr std::int64_t WAIT_ROUND_NS = 250 * NANOSECONDS_PER_MILLISECOND;

// Waits for a version of `active` not handled yet (13.5: the first start,
// or the next version after a refusal), feeding the watchdog. `what`, if
// not empty, is logged once when the wait starts, with the store's path.
Waited wait_for_version(ActiveFollower& follower,
                        std::optional<confstore::Version>& version,
                        StartWait& wait, Startup& startup,
                        std::string_view what, std::string_view idle_status,
                        const std::string& store) {
    Logger& logger = startup.logger;
    const std::optional<std::int64_t> feed = feed_period_ns(startup.settings);
    std::int64_t next_feed = monotonic_ns();
    std::string last_problem;
    bool waiting_logged = false;
    for (;;) {
        const std::int64_t now = monotonic_ns();
        std::string detail;
        Result<std::optional<confstore::Version>> seen =
            follower.poll(now, detail);
        note_watch(follower, logger);
        if (seen.ok() && seen.value().has_value()) {
            version = std::move(seen).value();
            return Waited::VERSION;
        }
        // D-321: ready, with the reason as the status, and waiting
        // in-process, so that the unit's start limit is never reached by
        // the wait.
        if (!wait.no_version(follower, !seen.ok(), std::move(detail),
                             last_problem, idle_status)) {
            return Waited::ERROR;
        }
        if (seen.ok() && !waiting_logged && !what.empty()) {
            logger.log(LogLevel::NOTICE, what, {{"STORE", store}});
            waiting_logged = true;
        }
        if (feed.has_value() && now >= next_feed) {
            // Best effort, as in the main loop: a watchdog that stays
            // unfed restarts the service.
            static_cast<void>(wait.notifier().watchdog());
            next_feed = now + *feed;
        }
        switch (wait_until(startup.signals, now + WAIT_ROUND_NS)) {
            case Wake::CHECK_DUE:
                break;
            case Wake::STOP:
                return Waited::STOP;
            case Wake::ERROR:
                logger.log(LogLevel::CRITICAL, "waiting for signals failed");
                return Waited::ERROR;
        }
    }
}

// The start from the version store (13.5, D-227): waits for `active`,
// builds from it or records its refusal and waits for the next version,
// then serves and follows `active`.
int start_from_store(const Options& options, std::ostream& err,
                     const RunHooks& hooks, Startup& startup) {
    Logger& logger = startup.logger;
    std::string watch_detail;
    Result<ActiveFollower> follower =
        ActiveFollower::open(options.store_dir, watch_detail);
    if (!follower.ok()) {
        fail(&logger, err, "cannot open the version store", follower.status(),
             options.store_dir);
        return EXIT_ERROR;
    }
    if (!follower.value().watching()) {
        logger.log(LogLevel::WARNING,
                   "cannot watch the version store; active is looked at "
                   "every 5 s",
                   {{"DETAIL", watch_detail}});
    }
    // Not through a link: the record is written only where the unit made
    // the directory (the committee on PR 310).
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd run_dir(::open(options.run_dir.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (!run_dir.valid()) {
        fail(&logger, err, "cannot open the run directory",
             Status(StatusCode::IO_ERROR, "the run directory is not usable"),
             options.run_dir + ": " + std::generic_category().message(errno));
        return EXIT_ERROR;
    }
    const scada::tag::HostOptions host_settings =
        host_options(options, hooks, clock_pause(startup.signals, hooks));
    Notifier notifier(startup.settings);
    // D-321 (revises D-227): readiness is reported while scada-tagd waits
    // for a first `active` or for a store or tag set that cannot be read,
    // with the reason as the status, so that the unit's start limit is
    // never reached by a wait; it waits in-process instead of being ended
    // by its start timeout.
    StartWait wait(notifier, logger, err, hooks.failing_warning_period_ns);
    std::string_view what = "no active configuration; waiting";
    std::string_view idle_status = "No active configuration; waiting for one";
    std::string_view logged_what;
    std::string last_unreadable;
    for (;;) {
        std::optional<confstore::Version> version;
        // A wait record is logged once, not again at each look that finds
        // the same unreadable version.
        const std::string_view to_log = what == logged_what ? "" : what;
        logged_what = what;
        switch (wait_for_version(follower.value(), version, wait, startup,
                                 to_log, idle_status, options.store_dir)) {
            case Waited::VERSION:
                break;
            case Waited::STOP:
                logger.log(LogLevel::NOTICE,
                           "stopped on request while waiting for a version");
                static_cast<void>(notifier.stopping());
                return EXIT_OK;
            case Waited::ERROR:
                return EXIT_ERROR;
        }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): set with VERSION
        BuildResult result = build_from(*version, host_settings, run_dir.get(),
                                        logger, err, options, last_unreadable);
        if (result.built == Built::STOPPED) {
            return EXIT_OK;
        }
        if (result.built == Built::FAILED) {
            return EXIT_ERROR;
        }
        if (result.built == Built::UNREADABLE) {
            // Not handled: the next 5 s look gives the version again. No
            // record (it is no refusal, D-227); ready with the problem as
            // the status, and the episode of D-321.
            if (!wait.show("The tag set of version " +
                           std::to_string(version->number) +
                           " cannot be read: " + last_unreadable +
                           "; looking again in 5 s")) {
                return EXIT_ERROR;
            }
            wait.failed(confstore::version_name(version->number) + ": " +
                        last_unreadable);
            continue;
        }
        follower.value().handled(version->number);
        if (result.built == Built::REFUSED) {
            // 13.5: --observe's 30 s start once the refusal is recorded.
            // The services do not wait for this: they wait for a
            // generation (D-227).
            wait.ended("refused");
            if (!wait.show("Refused version " +
                           std::to_string(version->number))) {
                return EXIT_ERROR;
            }
            what = "the active version is refused; waiting for the next one";
            idle_status = {};
            continue;
        }
        GenerationHost& host = *result.host;
        SuspendWatch suspend;
        announce(logger, host, suspend);
        report_config(host, version->meta, logger);
        wait.ended("built");
        if (!wait.show("Generation " + std::to_string(host.generation()))) {
            return EXIT_ERROR;
        }
        Following following{.follower = std::move(follower).value(),
                            .generation_hash = version->meta.config_hash,
                            .last_problem = {},
                            .last_unreadable = {}};
        return serve(host, notifier, startup.settings, startup.signals, logger,
                     suspend, hooks, &following);
    }
}

int start(const Options& options, std::ostream& err, const RunHooks& hooks) {
    std::optional<Startup> startup = prepare(err);
    if (!startup.has_value()) {
        return EXIT_ERROR;
    }
    if (const std::optional<std::string>& path = options.tag_set_path;
        path.has_value()) {
        return start_from_file(options, *path, err, hooks, *startup);
    }
    return start_from_store(options, err, hooks, *startup);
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
