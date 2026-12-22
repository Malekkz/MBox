#ifndef SCADA_TAGD_REPORT_LOG_H
#define SCADA_TAGD_REPORT_LOG_H

// The log records of the liveness check of scada-tagd, each with a fixed
// journald MESSAGE_ID (decision D-47, issue #61). Private to libscada-tagd;
// the IDs and fields are documented in its README.
//
// The IDs and fields are a provisional diagnostic input for the alarm
// service of a later phase, not an authority: any local process can write
// a journal record with the same fields.

#include "late_log.h"

#include "scada/common/log.h"
#include "scada/tag/generation_host.h"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace scada::tagd {

// MESSAGE_ID of each record kind: 128 bits as 32 lower-case hexadecimal
// digits, the journal's form. Never changed once released; a new meaning
// takes a new ID.
inline constexpr std::string_view MESSAGE_ID_PROCESS_DOWN =
    "51ad850aac4848fab6eade0000eaa868";
inline constexpr std::string_view MESSAGE_ID_PROCESS_UP =
    "3e293a9e793b4fa08fafb02b5f16ae7f";
inline constexpr std::string_view MESSAGE_ID_HEARTBEAT_LATE =
    "31aad0d613b645d39a83e7978c4531ec";
inline constexpr std::string_view MESSAGE_ID_HEARTBEAT_LATE_BEFORE =
    "c4de2438d3574ca38f45771de9254e3a";
inline constexpr std::string_view MESSAGE_ID_PROCESS_RESTARTED =
    "f35dfeb8e8124cc88b219cabf6947b00";
// The start's wait for a usable version keeps failing: a WARNING every
// 10 min while it lasts, and a NOTICE when it ends after one (decision
// D-321, configuration schemas 13.5).
inline constexpr std::string_view MESSAGE_ID_WAIT_FAILING =
    "99d2384f23364e82ae6d33159def3a0e";
inline constexpr std::string_view MESSAGE_ID_WAIT_FAILING_ENDED =
    "7df8c54b3af3485d9c8cbcea748ebb35";
// A queue file created anew inside a generation: on an events queue, the
// record of possibly lost audit records (issue #53, decision D-49).
inline constexpr std::string_view MESSAGE_ID_QUEUE_RECREATED =
    "330f9ce1bb0547c098562d406ce2f774";
// A queue's `write_seq` fell in the same file (decision D-51).
inline constexpr std::string_view MESSAGE_ID_QUEUE_WRITE_SEQ_FELL =
    "d673f795274a49d1882153ae03003b15";
// The tag set of a new active version is refused while a generation runs
// (configuration schemas 13.5 G2; decision D-228).
inline constexpr std::string_view MESSAGE_ID_GENERATION_CHANGE_REFUSED =
    "0f17a441e3574a45914be43960941ea8";
// The generation change failed for a fault of the unit while a generation
// runs; the generation is kept (the lead's ruling on D-228).
inline constexpr std::string_view MESSAGE_ID_GENERATION_CHANGE_FAILED =
    "42bd877293a343c29d82226082247f73";
inline constexpr std::string_view MESSAGE_ID_PROCESS_NOT_ATTACHED =
    "0f57ce3d6dbc4891abd0e55e240f04f9";
inline constexpr std::string_view MESSAGE_ID_RECORDS_UNCONSUMED =
    "42c8e35948cb467eb6d894d3bb0476a8";
// Retain problems, one ID each (decision D-59, point 3).
inline constexpr std::string_view MESSAGE_ID_RETAIN_FILE_REJECTED =
    "586ec48106f748609721eef8957c56d5";
inline constexpr std::string_view MESSAGE_ID_RETAIN_WRITE_FAILED =
    "974151cda6fa452a998a576b2bb09bce";
inline constexpr std::string_view MESSAGE_ID_RETAIN_DIRECTORY_UNUSABLE =
    "8df1e064b8464d59ad5fa42e9a3070e4";
inline constexpr std::string_view MESSAGE_ID_STILL_ATTACHED_AT_TIMEOUT =
    "349b6814c6cc4a2fafa5d3d1af16e7a7";
inline constexpr std::string_view MESSAGE_ID_RETAIN_WRITER_BOUND =
    "0031dfe3391142b0b9fa995b07115e10";
inline constexpr std::string_view MESSAGE_ID_VALUES_UNSAVED_AT_EXIT =
    "7cf5c1c8535f44f6a297db538666d7a3";
inline constexpr std::string_view MESSAGE_ID_MOVED_VALUES_INCOMPLETE =
    "624f9b58ba224d5eadd528279c0f8e7d";
inline constexpr std::string_view MESSAGE_ID_RETAIN_NOW_LATE =
    "51a87b54784a4a21bd45dfb59069996d";
inline constexpr std::string_view MESSAGE_ID_ALIVE_WRITE_FAILED =
    "b406f73171184aa6891491ba8e1be9dc";
inline constexpr std::string_view MESSAGE_ID_CLOCK_NOT_SYNCHRONISED =
    "06d76e7575f84222a2addbc95ee1fae9";
inline constexpr std::string_view MESSAGE_ID_ALIVE_UNSAVED_AT_EXIT =
    "fcf967a2b58d48e0a0b13081e9dc43a8";
inline constexpr std::string_view MESSAGE_ID_AMBIGUOUS_RESTORE =
    "59fc92b9ab9645b7b0613eee3691750c";
// More regions of other processes cannot be mapped than at the previous
// check (tag database 3.3; decision D-271).
inline constexpr std::string_view MESSAGE_ID_REGIONS_REFUSED =
    "e3a42dfe0ca849f693b22534e2a7115e";
// More retain watches failed for want of memory since start than at the
// last record (tag database 11.3; decisions D-262, D-277).
inline constexpr std::string_view MESSAGE_ID_RETAIN_NOT_WATCHED =
    "253e2367744040eb8f46df84279d8a96";
// A process attached to a generation of another layout version, which
// scada-tagd cannot retire: an upgrade without the stop of every service
// (#234; decision D-300).
inline constexpr std::string_view MESSAGE_ID_FOREIGN_LAYOUT_ATTACHED =
    "e884dc873bdd4145a04eff5acdaebb72";
// A retired generation of another layout version still locked at its
// timeout, kept instead of removed (tag database 11.3; #234, D-304).
inline constexpr std::string_view MESSAGE_ID_RETIRED_GENERATION_KEPT =
    "c904688c80344b119a18f2c4202cee04";
// Such a kept generation removed once its last lock was released: the end
// of what MESSAGE_ID_RETIRED_GENERATION_KEPT began (D-304).
inline constexpr std::string_view MESSAGE_ID_KEPT_GENERATION_REMOVED =
    "23e7b6a172ca49b5877e4acc84ddcf98";

// The retain watch counts of the last `retain values not watched` record,
// or 0 before the first: a record is made only when a count rose. Each
// process starts from 0, as its counts do.
struct WatchFailuresLogged {
    std::uint64_t failures = 0;
    std::uint64_t lost = 0;
};

// Logs records of late heartbeats: `heartbeat late` at WARNING, or, for a
// baseline, `heartbeat late before this check` at INFO.
void log_late(scada::Logger& logger, std::span<const LateRecord> records);

// Logs, for a retired generation removed or abandoned, each queue that
// still held records (decision D-54): WARNING, `audit records left
// unconsumed in a removed generation` for an events queue, `records left
// unconsumed ...` for the others, with GENERATION, QUEUE, RECORDS (a count
// or "unknown") and, for a known count, FIRST_SEQ and END_SEQ.
void log_unconsumed(scada::Logger& logger,
                    const scada::tag::RetiredGeneration& retired);

// Logs one retain problem with the MESSAGE_ID of its kind (decision D-59):
// `retain file ignored` (WARNING), `retain file not written` (WARNING),
// `retain writer did not finish within its bound` (ERROR), `values unsaved
// at exit` (ERROR) or `retain files not all read for moved tags` (ERROR),
// with SUBJECT and DETAIL.
void log_retain_problem(scada::Logger& logger,
                        const scada::tag::RetainProblem& problem);

// Logs what the start did about the clock (contract 1.2, section 3.4;
// decision D-171): nothing if it did not wait; NOTICE `clock synchronised`
// with WAITED_MS; otherwise WARNING `clock not synchronised at start`, with
// WAITED_MS and MESSAGE_ID: values with an age bound from another boot are
// then restored BAD.
void log_clock_wait(scada::Logger& logger, const scada::tag::ClockWait& wait);

// Logs, for a retired generation removed after its timeout, each process
// still attached to it: WARNING, `process still attached to a retired
// generation`, with GENERATION and PROCESS ("<name> (pid <pid>)").
void log_still_attached(scada::Logger& logger,
                        const scada::tag::RetiredGeneration& retired);

// Logs, when `refused.rose`, that more regions of other processes cannot
// be mapped than at the previous check: WARNING, `regions refused`, with
// NOW, and GENERATION, KIND (SCADA_REGION_*), INDEX and ERRNO of one of
// them (D-271). Nothing otherwise.
void log_regions_refused(scada::Logger& logger,
                         const scada::tag::RegionsRefused& refused);

// Logs each process of `attached` that this check is the first to find
// attached to a generation of another layout version: CRITICAL, `process
// attached to a generation of another layout version`, with GENERATION,
// LAYOUT_VERSION and PROCESS (D-300). Nothing for one found before.
void log_foreign_attached(
    scada::Logger& logger,
    const std::vector<scada::tag::ForeignAttached>& attached);

// Logs what a check did with one retired generation (section 11.3): a kept
// one as log_generation_kept alone, in place of the timeout's records
// (D-304); otherwise the processes still attached and the records left
// unconsumed, then its removal (NOTICE, or WARNING after the timeout; the
// removal of a kept one as log_kept_generation_removed), its abandonment
// or a failed removal (ERROR), each with GENERATION.
void log_retired(scada::Logger& logger,
                 const scada::tag::RetiredGeneration& retired);

// Logs a retired generation of another layout version kept at its timeout
// (`retired.kept`; D-304): WARNING, `retired generation kept`, with
// GENERATION, LAYOUT_VERSION, HOLDERS (how many processes hold it),
// PROCESSES (those whose lock is held) and LOCK_UNKNOWN (those whose lock
// could not be tried, or `directory not listable`), each list cut to fit a
// field with ", ...".
void log_generation_kept(scada::Logger& logger,
                         const scada::tag::RetiredGeneration& retired);

// Logs the removal of a generation that was kept (`retired.was_kept` and
// `removed`; D-304): NOTICE, `kept generation removed`, with GENERATION
// and LAYOUT_VERSION.
void log_kept_generation_removed(scada::Logger& logger,
                                 const scada::tag::RetiredGeneration& retired);

// Logs, when `report` counts more failed retain watches, or more that could
// not be kept for a retry, than `logged` holds (D-277): ERROR, `retain
// values not watched`, with FAILURES_TOTAL and LOST_TOTAL (the totals since
// start) and GENERATION (`generation`, the current one), then sets `logged`
// to the counts. Nothing while neither rose: one record per rise, not one
// per check.
void log_watch_failures(scada::Logger& logger,
                        const scada::tag::CheckReport& report,
                        std::uint64_t generation, WatchFailuresLogged& logged);

// Logs that the retain directory is not usable at the start: CRITICAL,
// `the retain directory is not usable`, with DIRECTORY, STATUS and DETAIL.
void log_retain_directory_unusable(scada::Logger& logger,
                                   std::string_view directory,
                                   std::string_view status,
                                   std::string_view detail);

// Logs what one liveness check made at `now_mono_ns` found: each process
// not attached at the first check of a new generation, every change
// of a `down` flag, every restart, late heartbeats after the rate limit of
// `late_log`, every change of a queue's state, and every swept entry. Changes
// and restarts are not rate limited.
void log_report(scada::Logger& logger, const scada::tag::CheckReport& report,
                LateLog& late_log, std::int64_t now_mono_ns);

}  // namespace scada::tagd

#endif  // SCADA_TAGD_REPORT_LOG_H
