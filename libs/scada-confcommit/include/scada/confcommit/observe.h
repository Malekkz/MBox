#ifndef SCADA_CONFCOMMIT_OBSERVE_H
#define SCADA_CONFCOMMIT_OBSERVE_H

// The observer of the apply (configuration schemas contract 13.5 R3 and
// G5, 13.6; D-190's "observer of the apply"; decision D-210): after a
// commit moved `active`, it reads what the services report in the tag
// database for up to 30 s, decides the result, switches `active` back
// after a refused G2, and records the result in the history and
// `apply.json`. The reports come through `ReportSource`: on the unit a
// wrapper over `scada_tag_observe` (libscada-confcommit-tag), in tests a
// fake. Called with the store lock held, as every function of this
// library.

#include "scada/common/result.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confcommit {

// The value of `sys.proc.<process>.config_id` for a `config_id` (12.5):
// its first 64 bits, the first 16 hexadecimal digits read most significant
// first. Nothing for a text that is not a digest.
[[nodiscard]] std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept;

// What one process reports (12.5): each value none when it cannot be read.
struct ProcessReading {
    std::optional<std::uint64_t> config_id;
    std::optional<std::int64_t> config_state;
};

// The `config_state` values of 12.5.
inline constexpr std::int64_t STATE_LOADING = 0;
inline constexpr std::int64_t STATE_APPLIED = 1;
inline constexpr std::int64_t STATE_REFUSED = 2;
inline constexpr std::int64_t STATE_WAITING = 3;

// Where the observer reads the reports.
class ReportSource {
public:
    ReportSource() = default;
    virtual ~ReportSource() = default;
    ReportSource(const ReportSource&) = delete;
    ReportSource& operator=(const ReportSource&) = delete;
    ReportSource(ReportSource&&) = delete;
    ReportSource& operator=(ReportSource&&) = delete;

    // The processes of the tag set of `version`, each once.
    [[nodiscard]] virtual Result<std::vector<std::string>> processes(
        const confstore::Store& store, VersionNumber version) = 0;
    // The `config_hash` of the generation now current, as 64 lower-case
    // hexadecimal digits; none while there is none (after a boot before
    // `scada-tagd` built one, or when it refused at its start).
    [[nodiscard]] virtual std::optional<std::string> generation_hash() = 0;
    // `sys.proc.<process>.config_id` and `config_state` in the generation
    // now current. An id only with its own state (#289, decision D-232);
    // nothing while the pair cannot be read whole.
    [[nodiscard]] virtual ProcessReading read(const std::string& process) = 0;
};

// The clocks of an observation and its waits, so that the tests run it in
// no real time.
class ObserverClock {
public:
    ObserverClock() = default;
    virtual ~ObserverClock() = default;
    ObserverClock(const ObserverClock&) = delete;
    ObserverClock& operator=(const ObserverClock&) = delete;
    ObserverClock(ObserverClock&&) = delete;
    ObserverClock& operator=(ObserverClock&&) = delete;

    // The wall clock, in ms since the Unix epoch, for the records.
    [[nodiscard]] virtual std::int64_t now_ms() = 0;
    // A monotonic clock, in ms, for the time an apply took.
    [[nodiscard]] virtual std::int64_t steady_ms() = 0;
    // Waits `duration`, or less if a signal comes.
    virtual void wait(std::chrono::milliseconds duration) = 0;
};

// The system's clocks.
[[nodiscard]] ObserverClock& system_observer_clock() noexcept;

// The bounds of 13.5 and 13.6.
inline constexpr std::chrono::milliseconds OBSERVE_WINDOW{30'000};
inline constexpr std::chrono::milliseconds RELOAD_LIMIT{2'000};
inline constexpr std::chrono::milliseconds DEFAULT_RESTART_LIMIT{5'000};
inline constexpr std::chrono::milliseconds OBSERVE_POLL{100};

struct ObserveSetup {
    // R3 and G5: the reports are waited for this long.
    std::chrono::milliseconds window = OBSERVE_WINDOW;
    // How often the reports are read.
    std::chrono::milliseconds poll = OBSERVE_POLL;
    // The limit between `applied` and `late`: 2 s for a reload (reference
    // 15.2); `data_plane.generation_change_limit` for a restart.
    std::chrono::milliseconds reload_limit = RELOAD_LIMIT;
    std::chrono::milliseconds restart_limit = DEFAULT_RESTART_LIMIT;
    // When the window started, on `steady_ms`: for the command that
    // committed, the rename of `active`; none for now (13.5, "when the 30 s
    // start").
    std::optional<std::int64_t> start_steady_ms;
    // The result is marked "after restart" (`--observe` after a boot).
    bool after_restart = false;
    // False when the apply is observed again after its holder was gone
    // (`finish_earlier_apply`): the times are recorded as unknown, and all
    // reports present give `applied`, never a claim of being within the
    // limit (the review of PR 258).
    bool times_known = true;
    // Set by a SIGINT or SIGTERM handler: the observation ends at once and
    // records `incomplete` (the review of slice 102d, Q1).
    const std::atomic<bool>* stop = nullptr;
    // Where `scada-tagd`'s refusal record is (13.5).
    RefusedRecordPlace refused;
};

// What an observation found and recorded.
struct ObservedApply {
    VersionNumber version = 0;
    confstore::ApplyKind kind = confstore::ApplyKind::RELOAD;
    confstore::ApplyState result = confstore::ApplyState::INCOMPLETE;
    // By process, in byte order: the time to its report, and its last
    // `config_state`. The processes not installed are not in it.
    std::vector<confstore::ProcessReport> reports;
    std::vector<std::string> not_installed;
    // The version `active` named before this one; none for the first.
    std::optional<VersionNumber> previous;
    // After a refused G2: the version `active` went back to.
    std::optional<VersionNumber> switched_back_to;
    // From the start of the window to the end of the observation.
    std::uint64_t elapsed_ms = 0;
    // Ended by `stop`.
    bool stopped = false;
    // The reason `scada-tagd` gave in a refusal record that was taken.
    std::string refusal_reason;
    // Why a refusal record that was there was not taken, for the log.
    std::string refusal_ignored;
};

// Observes the apply `apply.json` names, which must be `started` for the
// version `active` names, and records its result (13.5, 13.6):
//  - the processes of the version's tag set but those not installed
//    report the new `config_id` (`config_id_tag`) with state 1 or 2; a
//    state next to another `config_id` is an earlier apply's and is
//    ignored; for a restart a report counts only while the generation now
//    current has the new `config_hash` (G5), so the old generation, which
//    may report the same `config_id`, is never taken for the new one;
//  - all with state 1, every one within the limit: `applied`, else `late`;
//    any with state 2: `failed`, also when a stop follows; one missing at
//    the end of the window, or a stop: `incomplete`;
//  - for a restart, `scada-tagd` reporting state 2 with the new
//    `config_id`, or no generation and a refusal record of this boot for
//    the tag set of `active` (`read_tagd_refusal`, the generation looked
//    for again after it): `active` is switched back to the previous
//    version (`switch_back`) and the result is `failed`. With no previous
//    version the result is `failed` and nothing moves. `scada-tagd`'s state
//    2 is this apply's only if it appeared during the observation (first
//    read otherwise), or a refusal record of this boot for the new tag set,
//    written since `apply.json`'s `started_ms`, confirms it; else it is
//    waited past, and ends `incomplete` (D-210).
// FAILED_PRECONDITION when `apply.json` holds no `started` apply that
// `active` names (`recover` finishes the others); DATA_CORRUPT when it
// names `scada-tagd` as not installed.
[[nodiscard]] Result<ObservedApply> observe_apply(
    const confstore::Store& store, const confstore::StoreLock& lock,
    ReportSource& source, ObserverClock& clock, const ObserveSetup& setup,
    const StoreOwner& owner, FileOps& ops = system_file_ops());

// What an earlier command left (13.4): an apply `started` for the version
// `active` names, whose holder is gone, is observed again from now for
// the window and recorded. Nothing when there is no such apply. Run after
// `recover`, which finishes a switch back and an apply that never reached
// `active`.
[[nodiscard]] Result<std::optional<ObservedApply>> finish_earlier_apply(
    const confstore::Store& store, const confstore::StoreLock& lock,
    ReportSource& source, ObserverClock& clock, ObserveSetup setup,
    const StoreOwner& owner, FileOps& ops = system_file_ops());

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_OBSERVE_H
