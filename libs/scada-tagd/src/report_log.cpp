#include "report_log.h"

#include "late_log.h"

#include "scada/common/log.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/liveness.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::tagd {

namespace {

using scada::LogField;
using scada::LogLevel;
using scada::tag::DownReason;
using scada::tag::ProcessChange;
using scada::tag::QueueChange;
using scada::tag::QueueEvent;
using scada::tag::Restarts;
using scada::tag::SweptEntry;

constexpr std::int64_t NANOSECONDS_PER_MILLISECOND = 1'000'000;
constexpr std::int64_t NANOSECONDS_PER_MICROSECOND = 1'000;

void log_restarts(scada::Logger& logger, std::span<const Restarts> restarts) {
    for (const Restarts& restart : restarts) {
        // The texts live until the end of the iteration: a field borrows.
        const std::string added = std::to_string(restart.added);
        const std::string unseen = std::to_string(restart.unseen);
        const std::string total = std::to_string(restart.total);
        const std::array<LogField, 5> fields{{
            {"PROCESS", restart.process},
            {"RESTARTS", added},
            {"RESTARTS_UNSEEN", unseen},
            {"STARTS_TOTAL", total},
            {"MESSAGE_ID", MESSAGE_ID_PROCESS_RESTARTED},
        }};
        // WARNING when a life came and went between two checks: readers saw
        // the process down and no `process down` record says so. NOTICE
        // when the restart is the one logged as `process down` and `process
        // up`.
        logger.log(restart.unseen > 0 ? LogLevel::WARNING : LogLevel::NOTICE,
                   "process restarted", fields);
    }
}

// Logs a queue file created anew inside the generation (issue #53,
// condition C13): the system log keeps what `scada_queue_stats`, which is
// per process and lost at a restart, cannot. The records of the old file
// from the consumer's cursor up to its last `write_seq` are lost unless
// the consumer still holds the old file and takes them; hence "at most".
// On an events queue they are audit records.
void log_recreated(scada::Logger& logger, const QueueChange& queue) {
    const scada::tag::LostIds lost = scada::tag::lost_ids(queue);
    std::string reason = "followed by the consumer";
    if (!queue.base_seq.has_value()) {
        reason = "no base: the queue stops";
    } else if (*queue.base_seq < queue.old_write_seq) {
        reason = "base below the old write_seq: the queue stops";
    }
    const std::string base =
        queue.base_seq.has_value() ? std::to_string(*queue.base_seq) : "none";
    const std::string old_written = std::to_string(queue.old_write_seq);
    const std::string cursor =
        queue.cursor_known ? std::to_string(queue.cursor) : "unknown";
    // A true upper bound only with a base: every id of the old file is
    // below it. Without one, posts after the last check are not bounded.
    const std::string lost_at_most =
        lost.bounded ? std::to_string(lost.until - lost.from) : "unknown";
    const std::string range =
        "[" + std::to_string(lost.from) + ", " +
        (lost.bounded ? std::to_string(lost.until) : std::string("?")) + ")";
    const std::array<LogField, 8> fields{{
        {"QUEUE", queue.queue},
        {"BASE_SEQ", base},
        {"OLD_WRITE_SEQ", old_written},
        {"CURSOR", cursor},
        {"LOST_AT_MOST", lost_at_most},
        {"LOST_IDS", range},
        {"REASON", reason},
        {"MESSAGE_ID", MESSAGE_ID_QUEUE_RECREATED},
    }};
    const bool events = queue.queue.starts_with("events.");
    logger.log(LogLevel::WARNING,
               events ? "queue file created anew; audit records may be lost"
                      : "queue file created anew; records may be lost",
               fields);
}

// Logs a `write_seq` that fell in the same queue file (decision D-51):
// damage or a second producer, so ids may repeat; ERROR, since the
// queue's records can no longer be trusted.
void log_write_seq_fell(scada::Logger& logger, const QueueChange& queue) {
    const std::string old_written = std::to_string(queue.old_write_seq);
    const std::string written = std::to_string(queue.write_seq);
    logger.log(LogLevel::ERROR, "queue write_seq fell; ids may repeat",
               {{"QUEUE", queue.queue},
                {"OLD_WRITE_SEQ", old_written},
                {"WRITE_SEQ", written},
                {"MESSAGE_ID", MESSAGE_ID_QUEUE_WRITE_SEQ_FELL}});
}

}  // namespace

void log_late(scada::Logger& logger, std::span<const LateRecord> records) {
    for (const LateRecord& late : records) {
        // A late heartbeat is a moment in which readers saw the process
        // down (BAD with OWNER_DOWN, a gap on its rings), also when no
        // check fell into it. WARNING also when a change of the same
        // process was logged in the same check: the gap length is only
        // here. What the first look at a region finds is a baseline, logged
        // at INFO. The time is in microseconds, the unit of journald's own
        // monotonic stamps. The texts live until the end of the iteration:
        // a field borrows.
        const std::string added = std::to_string(late.added);
        const std::string total = std::to_string(late.total);
        const std::string longest =
            std::to_string(late.longest_gap_ns / NANOSECONDS_PER_MILLISECOND);
        const std::string last = std::to_string(late.last_late_mono_ns /
                                                NANOSECONDS_PER_MICROSECOND);
        const std::string checks = std::to_string(late.checks);
        const std::array<LogField, 7> fields{{
            {"PROCESS", late.process},
            {"LATE_BEATS", added},
            {"LATE_BEATS_TOTAL", total},
            {"LONGEST_GAP_MS", longest},
            {"LAST_LATE_MONO_US", last},
            {"CHECKS", checks},
            {"MESSAGE_ID", late.baseline ? MESSAGE_ID_HEARTBEAT_LATE_BEFORE
                                         : MESSAGE_ID_HEARTBEAT_LATE},
        }};
        if (late.baseline) {
            // Counted before this scada-tagd looked; not new.
            logger.log(LogLevel::INFO, "heartbeat late before this check",
                       fields);
        } else {
            logger.log(LogLevel::WARNING, "heartbeat late", fields);
        }
    }
}

void log_unconsumed(scada::Logger& logger,
                    const scada::tag::RetiredGeneration& retired) {
    const std::string generation = std::to_string(retired.generation);
    for (const scada::tag::UnconsumedQueue& queue : retired.unconsumed) {
        // Records a post accepted and nobody took. For an event queue,
        // actions whose records the journal lacks.
        const std::string_view message =
            queue.events
                ? "audit records left unconsumed in a removed generation"
                : "records left unconsumed in a removed generation";
        if (!queue.known) {
            logger.log(LogLevel::WARNING, message,
                       {{"GENERATION", generation},
                        {"QUEUE", queue.queue.empty() ? std::string("unknown")
                                                      : queue.queue},
                        {"RECORDS", "unknown"},
                        {"MESSAGE_ID", MESSAGE_ID_RECORDS_UNCONSUMED}});
            continue;
        }
        const std::string records = std::to_string(queue.records);
        const std::string first = std::to_string(queue.first);
        const std::string end = std::to_string(queue.end);
        logger.log(LogLevel::WARNING, message,
                   {{"GENERATION", generation},
                    {"QUEUE", queue.queue},
                    {"RECORDS", records},
                    {"FIRST_SEQ", first},
                    {"END_SEQ", end},
                    {"MESSAGE_ID", MESSAGE_ID_RECORDS_UNCONSUMED}});
    }
}

void log_retain_problem(scada::Logger& logger,
                        const scada::tag::RetainProblem& problem) {
    using scada::tag::RetainProblemKind;
    // The subject may be a file name found in the directory: outside
    // input, which the sinks escape and cut.
    LogLevel level = LogLevel::WARNING;
    std::string_view message;
    std::string_view message_id;
    switch (problem.kind) {
        case RetainProblemKind::FILE_REJECTED:
            message = "retain file ignored";
            message_id = MESSAGE_ID_RETAIN_FILE_REJECTED;
            break;
        case RetainProblemKind::WRITE_FAILED:
            message = "retain file not written";
            message_id = MESSAGE_ID_RETAIN_WRITE_FAILED;
            break;
        case RetainProblemKind::WRITER_BOUND:
            level = LogLevel::ERROR;
            message = "retain writer did not finish within its bound";
            message_id = MESSAGE_ID_RETAIN_WRITER_BOUND;
            break;
        case RetainProblemKind::UNSAVED_AT_EXIT:
            level = LogLevel::ERROR;
            message = "values unsaved at exit";
            message_id = MESSAGE_ID_VALUES_UNSAVED_AT_EXIT;
            break;
        case RetainProblemKind::ADOPTION_INCOMPLETE:
            level = LogLevel::ERROR;
            message = "retain files not all read for moved tags";
            message_id = MESSAGE_ID_MOVED_VALUES_INCOMPLETE;
            break;
        case RetainProblemKind::RETAIN_NOW_LATE:
            message = "retain_now change reached the disk late";
            message_id = MESSAGE_ID_RETAIN_NOW_LATE;
            break;
        case RetainProblemKind::ALIVE_WRITE_FAILED:
            message = "alive file not written";
            message_id = MESSAGE_ID_ALIVE_WRITE_FAILED;
            break;
        case RetainProblemKind::ALIVE_UNSAVED_AT_EXIT:
            level = LogLevel::ERROR;
            message = "alive file unsaved at exit";
            message_id = MESSAGE_ID_ALIVE_UNSAVED_AT_EXIT;
            break;
        case RetainProblemKind::AMBIGUOUS_RESTORE:
            message = "retained value ambiguous";
            message_id = MESSAGE_ID_AMBIGUOUS_RESTORE;
            break;
    }
    if (problem.kind == RetainProblemKind::AMBIGUOUS_RESTORE) {
        // Decision D-279: SUBJECT is the owner; KEPT_* the value taken and
        // OTHER_* one not taken, each value "<value> from <file>" and each
        // stamp written_time_ns/written_boottime_ns/boot_id/clock_synced.
        // Seven fields: a record holds at most LOG_MAX_FIELDS.
        const scada::tag::AmbiguousRestore& one = problem.ambiguous;
        logger.log(
            level, message,
            {{"SUBJECT", problem.subject},
             {"TAG", one.tag},
             {"KEPT_VALUE", one.kept_value + " from " + one.kept_file},
             {"KEPT_STAMP", one.kept_stamp},
             {"OTHER_VALUE", one.other_value + " from " + one.other_file},
             {"OTHER_STAMP", one.other_stamp},
             {"MESSAGE_ID", message_id}});
        return;
    }
    if (problem.kind == RetainProblemKind::UNSAVED_AT_EXIT) {
        // KEPT_WRITTEN_TIME_NS: the file of SUBJECT that survives the write
        // that did not finish; "none" if it has none.
        const std::string count = std::to_string(problem.unsaved_count);
        logger.log(
            level, message,
            {{"SUBJECT", problem.subject},
             {"DETAIL", problem.detail},
             {"UNSAVED_COUNT", count},
             {"UNSAVED_OWNERS", problem.unsaved_owners},
             {"KEPT_WRITTEN_TIME_NS", problem.kept_written_time_ns.empty()
                                          ? std::string("-")
                                          : problem.kept_written_time_ns},
             {"MESSAGE_ID", message_id}});
        return;
    }
    logger.log(level, message,
               {{"SUBJECT", problem.subject},
                {"DETAIL", problem.detail},
                {"MESSAGE_ID", message_id}});
}

void log_clock_wait(scada::Logger& logger, const scada::tag::ClockWait& wait) {
    if (!wait.waited) {
        return;
    }
    const std::string waited = std::to_string(wait.waited_ms);
    if (wait.synced) {
        logger.log(LogLevel::NOTICE, "clock synchronised",
                   {{"WAITED_MS", waited}});
        return;
    }
    logger.log(
        LogLevel::WARNING, "clock not synchronised at start",
        {{"WAITED_MS", waited},
         {"DETAIL", "values with an age bound from another boot restore BAD"},
         {"MESSAGE_ID", MESSAGE_ID_CLOCK_NOT_SYNCHRONISED}});
}

void log_still_attached(scada::Logger& logger,
                        const scada::tag::RetiredGeneration& retired) {
    const std::string generation = std::to_string(retired.generation);
    for (const std::string& process : retired.still_attached) {
        // Reference 5.5: a process that did not move to the new generation
        // in time. Its values were written, not marked FINAL.
        logger.log(LogLevel::WARNING,
                   "process still attached to a retired generation",
                   {{"GENERATION", generation},
                    {"PROCESS", process},
                    {"MESSAGE_ID", MESSAGE_ID_STILL_ATTACHED_AT_TIMEOUT}});
    }
}

void log_retain_directory_unusable(scada::Logger& logger,
                                   std::string_view directory,
                                   std::string_view status,
                                   std::string_view detail) {
    logger.log(LogLevel::CRITICAL, "the retain directory is not usable",
               {{"DIRECTORY", directory},
                {"STATUS", status},
                {"DETAIL", detail},
                {"MESSAGE_ID", MESSAGE_ID_RETAIN_DIRECTORY_UNUSABLE}});
}

// A region read as missing because it could not be mapped makes its
// process read as down to scada-tagd's readers (3.3); one record when the
// count rose, not at every check.
void log_regions_refused(scada::Logger& logger,
                         const scada::tag::RegionsRefused& refused) {
    if (!refused.rose) {
        return;
    }
    const scada::tag::RegionRefusal& example = refused.example;
    logger.log(LogLevel::WARNING, "regions refused",
               {{"NOW", std::to_string(refused.now)},
                {"GENERATION", std::to_string(example.generation)},
                {"KIND", std::to_string(example.kind)},
                {"INDEX", std::to_string(example.index)},
                {"ERRNO", std::to_string(example.error)},
                {"REGION", example.name},
                {"PROCESS", example.process},
                {"MESSAGE_ID", MESSAGE_ID_REGIONS_REFUSED}});
}

// A process of an older or newer build that scada-tagd cannot set RETIRING
// keeps running its outputs on the old generation (#234): the upgrade did
// not stop every service first. One record per process when first found.
void log_foreign_attached(
    scada::Logger& logger,
    const std::vector<scada::tag::ForeignAttached>& attached) {
    for (const scada::tag::ForeignAttached& found : attached) {
        if (!found.first_seen) {
            continue;
        }
        logger.log(LogLevel::CRITICAL,
                   "process attached to a generation of another layout version",
                   {{"GENERATION", std::to_string(found.generation)},
                    {"LAYOUT_VERSION", std::to_string(found.layout_version)},
                    {"PROCESS", found.process},
                    {"MESSAGE_ID", MESSAGE_ID_FOREIGN_LAYOUT_ATTACHED}});
    }
}

namespace {

// Names joined by ", ", cut with ", ..." to fit a log field
// (LOG_MAX_VALUE_BYTES); "none" if there are none.
std::string joined_names(const std::vector<std::string>& names) {
    constexpr std::string_view MORE = ", ...";
    constexpr std::size_t LIMIT = scada::LOG_MAX_VALUE_BYTES - MORE.size();
    if (names.empty()) {
        return "none";
    }
    std::string text;
    for (const std::string& name : names) {
        const std::size_t extra = (text.empty() ? 0 : 2) + name.size();
        if (text.size() + extra > LIMIT) {
            text += MORE;
            return text;
        }
        if (!text.empty()) {
            text += ", ";
        }
        text += name;
    }
    return text;
}

}  // namespace

// A generation of an older or newer build that its processes still hold at
// the timeout is kept, not removed (D-304): its directory and its regions
// stay in /dev/shm until they stop. Once per generation and life.
void log_generation_kept(scada::Logger& logger,
                         const scada::tag::RetiredGeneration& retired) {
    std::vector<std::string> held;
    std::vector<std::string> unknown;
    for (const scada::tag::RetiredGeneration::Holder& holder :
         retired.holders) {
        if (!holder.lock_unknown) {
            held.push_back(holder.process);
        } else {
            unknown.push_back(holder.process.empty()
                                  ? std::string("directory not listable")
                                  : holder.process);
        }
    }
    logger.log(LogLevel::WARNING, "retired generation kept",
               {{"GENERATION", std::to_string(retired.generation)},
                {"LAYOUT_VERSION", std::to_string(retired.layout_version)},
                {"HOLDERS", std::to_string(retired.holders.size())},
                {"PROCESSES", joined_names(held)},
                {"LOCK_UNKNOWN", joined_names(unknown)},
                {"MESSAGE_ID", MESSAGE_ID_RETIRED_GENERATION_KEPT}});
}

void log_retired(scada::Logger& logger,
                 const scada::tag::RetiredGeneration& retired) {
    if (retired.kept) {
        // In place of the timeout's records: it was not removed (D-304).
        log_generation_kept(logger, retired);
        return;
    }
    const std::string generation = std::to_string(retired.generation);
    log_still_attached(logger, retired);
    log_unconsumed(logger, retired);
    if (retired.removed && retired.was_kept) {
        log_kept_generation_removed(logger, retired);
    } else if (retired.removed) {
        logger.log(retired.timed_out ? LogLevel::WARNING : LogLevel::NOTICE,
                   retired.timed_out
                       ? "retired generation removed after the timeout, "
                         "with processes still attached"
                       : "retired generation removed",
                   {{"GENERATION", generation}});
    } else if (retired.abandoned) {
        logger.log(LogLevel::ERROR,
                   "a retired generation cannot be removed; it stays until "
                   "the next boot",
                   {{"GENERATION", generation}});
    } else {
        logger.log(LogLevel::ERROR, "cannot remove a retired generation",
                   {{"GENERATION", generation}});
    }
}

void log_kept_generation_removed(scada::Logger& logger,
                                 const scada::tag::RetiredGeneration& retired) {
    logger.log(LogLevel::NOTICE, "kept generation removed",
               {{"GENERATION", std::to_string(retired.generation)},
                {"LAYOUT_VERSION", std::to_string(retired.layout_version)},
                {"MESSAGE_ID", MESSAGE_ID_KEPT_GENERATION_REMOVED}});
}

// A watch that failed leaves values written meanwhile in memory only until
// a later check makes it, and one that could not be kept leaves a retired
// generation to be finished late (D-262): the unit lacks memory.
void log_watch_failures(scada::Logger& logger,
                        const scada::tag::CheckReport& report,
                        std::uint64_t generation, WatchFailuresLogged& logged) {
    if (report.retain_watch_failures <= logged.failures &&
        report.retain_watch_failures_lost <= logged.lost) {
        return;
    }
    logged = {.failures = report.retain_watch_failures,
              .lost = report.retain_watch_failures_lost};
    logger.log(LogLevel::ERROR, "retain values not watched",
               {{"FAILURES_TOTAL", std::to_string(logged.failures)},
                {"LOST_TOTAL", std::to_string(logged.lost)},
                {"GENERATION", std::to_string(generation)},
                {"MESSAGE_ID", MESSAGE_ID_RETAIN_NOT_WATCHED}});
}

void log_report(scada::Logger& logger, const scada::tag::CheckReport& report,
                LateLog& late_log, std::int64_t now_mono_ns) {
    // One record each, not one list: a field holds at most
    // LOG_MAX_VALUE_BYTES, too few for the names of a large tag set.
    for (const std::string& process : report.not_attached) {
        logger.log(LogLevel::INFO, "process not attached",
                   {{"PROCESS", process},
                    {"MESSAGE_ID", MESSAGE_ID_PROCESS_NOT_ATTACHED}});
    }
    for (const ProcessChange& change : report.changes) {
        if (change.reason == DownReason::NONE) {
            logger.log(LogLevel::NOTICE, "process up",
                       {{"PROCESS", change.process},
                        {"MESSAGE_ID", MESSAGE_ID_PROCESS_UP}});
        } else {
            logger.log(LogLevel::WARNING, "process down",
                       {{"PROCESS", change.process},
                        {"REASON", scada::tag::to_string(change.reason)},
                        {"MESSAGE_ID", MESSAGE_ID_PROCESS_DOWN}});
        }
    }
    log_restarts(logger, report.restarts);
    log_regions_refused(logger, report.regions_refused);
    log_foreign_attached(logger, report.foreign_attached);
    log_late(logger, late_log.admit(report.late, now_mono_ns));
    for (const QueueChange& queue : report.queues) {
        // A broken queue refuses every post and delivers nothing until the
        // next generation (contract 9.2): actions that need it are refused.
        // Each is logged once per change, not at every check.
        const std::string cursor = std::to_string(queue.cursor);
        const std::string written = std::to_string(queue.write_seq);
        const std::string capacity = std::to_string(queue.capacity);
        const std::array<LogField, 5> fields{{
            {"QUEUE", queue.queue},
            {"CURSOR", cursor},
            {"WRITE_SEQ", written},
            {"CAPACITY", capacity},
            {"REASON", queue.replaced ? "replaced" : "out of range"},
        }};
        switch (queue.event) {
            case QueueEvent::BROKEN:
                logger.log(LogLevel::WARNING, "queue broken", fields);
                break;
            case QueueEvent::NO_LONGER_BROKEN:
                logger.log(LogLevel::NOTICE, "queue no longer broken",
                           std::span(fields).first(4));
                break;
            case QueueEvent::MISSING:
                logger.log(LogLevel::WARNING, "queue file missing",
                           std::span(fields).first(1));
                break;
            case QueueEvent::FOUND:
                logger.log(LogLevel::NOTICE, "queue file found again",
                           std::span(fields).first(1));
                break;
            case QueueEvent::RECREATED:
                log_recreated(logger, queue);
                break;
            case QueueEvent::WRITE_SEQ_FELL:
                log_write_seq_fell(logger, queue);
                break;
        }
    }
    for (const SweptEntry& entry : report.swept) {
        // The name is outside input; the sinks escape it and cut it.
        if (entry.removed) {
            logger.log(LogLevel::WARNING,
                       "removed an entry that does not belong in the "
                       "generation directory",
                       {{"ENTRY", entry.name}});
        } else {
            logger.log(LogLevel::ERROR,
                       "cannot remove an entry that does not belong in the "
                       "generation directory",
                       {{"ENTRY", entry.name}});
        }
    }
}

}  // namespace scada::tagd
