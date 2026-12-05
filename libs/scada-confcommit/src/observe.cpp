// The observer of the apply (configuration schemas 13.5 R3 and G5, 13.6;
// decision D-210).

#include "scada/confcommit/observe.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::confcommit {

namespace {

using confstore::ApplyKind;
using confstore::ApplyRecord;
using confstore::ApplyState;
using confstore::ProcessReport;

constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory to observe the apply"};
constexpr Status NOTHING_TO_OBSERVE{
    StatusCode::FAILED_PRECONDITION,
    "apply.json holds no started apply of the version active names"};
constexpr Status TAGD_NOT_INSTALLED{
    StatusCode::DATA_CORRUPT,
    "apply.json names scada-tagd as not installed; no result is recorded"};
constexpr Status BAD_PROCESSES{
    StatusCode::DATA_CORRUPT,
    "the processes of the version's tag set are not process names"};

constexpr std::size_t ID_TAG_DIGITS = 16;
constexpr unsigned HEX_BASE = 16;
constexpr unsigned DECIMAL_DIGITS = 10;

class SystemObserverClock final : public ObserverClock {
public:
    std::int64_t now_ms() override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
    std::int64_t steady_ms() override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    void wait(std::chrono::milliseconds duration) override {
        // nanosleep returns early on a signal, so a SIGINT ends the wait.
        const auto seconds =
            std::chrono::duration_cast<std::chrono::seconds>(duration);
        timespec request{};
        request.tv_sec = static_cast<std::time_t>(seconds.count());
        request.tv_nsec = static_cast<long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration -
                                                                 seconds)
                .count());
        static_cast<void>(::nanosleep(&request, nullptr));
    }
};

// What the observation knows of one process waited for.
struct Waited {
    std::optional<std::uint64_t> elapsed_ms;
    std::optional<std::int64_t> last_state;
    bool refused = false;
};

// The apply `apply.json` names, `started` for the version `active` names;
// none if there is no such apply.
Result<std::optional<ApplyRecord>> started_apply(
    const confstore::Store& store) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), std::string(confstore::APPLY_FILE),
        confstore::MAX_APPLY_BYTES);
    if (!text.ok()) {
        return text.status().code() == StatusCode::NOT_FOUND
                   ? Result<std::optional<ApplyRecord>>(std::nullopt)
                   : Result<std::optional<ApplyRecord>>(text.status());
    }
    Result<ApplyRecord> record = confstore::read_apply_record(text.value());
    if (!record.ok()) {
        return record.status();
    }
    if (record.value().state != ApplyState::STARTED) {
        return std::optional<ApplyRecord>();
    }
    const Result<VersionNumber> active = store.active_number();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND
                   ? Result<std::optional<ApplyRecord>>(std::nullopt)
                   : Result<std::optional<ApplyRecord>>(active.status());
    }
    if (active.value() != record.value().version) {
        return std::optional<ApplyRecord>();
    }
    return std::optional<ApplyRecord>(std::move(record).value());
}

// One observation, from its setup to its result.
class Observation {
public:
    Observation(ReportSource& source, ObserverClock& clock,
                const ObserveSetup& setup)
        : source_(&source), clock_(&clock), setup_(&setup) {}

    // Waits for the reports of `processes` for `id` until all came, the
    // window ends, a stop, or a refused G2 of a restart.
    void run(const std::vector<std::string>& processes,
             std::uint64_t config_tag, ApplyKind kind,
             const std::string& config_hash, std::int64_t started_ms) {
        started_ms_ = started_ms;
        for (const std::string& process : processes) {
            waited_.emplace(process, Waited{});
        }
        start_ = setup_->start_steady_ms.value_or(clock_->steady_ms());
        while (true) {
            if (setup_->stop != nullptr &&
                setup_->stop->load(std::memory_order_relaxed)) {
                stopped_ = true;
                break;
            }
            // G5: for a restart, a report counts only from the new
            // generation. The old one may already report the same
            // `config_id` (a restart with the tree unchanged, as the
            // automatic commit of a changed uid), and G2 has not run yet
            // (the review of PR 258, B1).
            const bool counts = kind == ApplyKind::RELOAD ||
                                source_->generation_hash() == config_hash;
            read_all(config_tag, counts);
            if (kind == ApplyKind::RESTART && g2_refused(config_hash)) {
                break;
            }
            if (all_reported() || elapsed() >= setup_->window.count()) {
                break;
            }
            clock_->wait(setup_->poll);
        }
        elapsed_ =
            static_cast<std::uint64_t>(std::max<std::int64_t>(elapsed(), 0));
    }

    // The result of 13.6 for what was seen (a refused G2 aside).
    [[nodiscard]] ApplyState result(ApplyKind kind) const {
        // A refusal seen is final, a stop after it included (the review of
        // PR 258, S1).
        const bool any_refused = std::ranges::any_of(
            waited_, [](const auto& entry) { return entry.second.refused; });
        if (any_refused) {
            return ApplyState::FAILED;
        }
        if (stopped_ || !all_reported()) {
            return ApplyState::INCOMPLETE;
        }
        // An apply observed again after its holder was gone makes no claim
        // on the time it took (the review of PR 258).
        if (!setup_->times_known) {
            return ApplyState::APPLIED;
        }
        const std::chrono::milliseconds limit = kind == ApplyKind::RELOAD
                                                    ? setup_->reload_limit
                                                    : setup_->restart_limit;
        const bool in_time =
            std::ranges::all_of(waited_, [limit](const auto& entry) {
                return entry.second.elapsed_ms.value_or(0) <=
                       static_cast<std::uint64_t>(limit.count());
            });
        return in_time ? ApplyState::APPLIED : ApplyState::LATE;
    }

    // The reports, by process in byte order.
    [[nodiscard]] std::vector<ProcessReport> reports() const {
        std::vector<ProcessReport> out;
        out.reserve(waited_.size());
        for (const auto& [process, seen] : waited_) {
            ProcessReport report;
            report.process = process;
            if (setup_->times_known) {
                report.elapsed_ms = seen.elapsed_ms;
            }
            if (seen.last_state.has_value() && *seen.last_state >= 0 &&
                *seen.last_state <= STATE_WAITING) {
                report.config_state =
                    static_cast<std::uint8_t>(*seen.last_state);
            }
            out.push_back(std::move(report));
        }
        return out;
    }

    [[nodiscard]] bool g2_was_refused() const noexcept { return g2_refused_; }
    [[nodiscard]] bool stopped() const noexcept { return stopped_; }
    [[nodiscard]] std::uint64_t elapsed_ms() const noexcept { return elapsed_; }
    [[nodiscard]] const std::string& refusal_reason() const noexcept {
        return refusal_reason_;
    }
    [[nodiscard]] const std::string& refusal_ignored() const noexcept {
        return refusal_ignored_;
    }

private:
    [[nodiscard]] std::int64_t elapsed() const {
        return clock_->steady_ms() - start_;
    }

    // Reads the reports; with `counts` false (a restart before the new
    // generation) only the last states and `scada-tagd`'s refusal are kept.
    void read_all(std::uint64_t config_tag, bool counts) {
        for (auto& [process, seen] : waited_) {
            if (seen.elapsed_ms.has_value()) {
                continue;
            }
            // `read` takes the id, then the state (#289, D-232; the order is
            // in TagReportSource::read): with writers writing the state
            // first, a new id is only ever seen with its own state.
            const ProcessReading reading = source_->read(process);
            if (reading.config_state.has_value()) {
                seen.last_state = reading.config_state;
            }
            if (process == "tagd" && reading.config_id.has_value() &&
                reading.config_state.has_value() &&
                !(reading.config_id == config_tag &&
                  reading.config_state == STATE_REFUSED)) {
                tagd_seen_other_ = true;
            }
            // A state counts only together with its `config_id` (12.5).
            if (reading.config_id != config_tag ||
                (reading.config_state != STATE_APPLIED &&
                 reading.config_state != STATE_REFUSED)) {
                continue;
            }
            // Before the new generation, only `scada-tagd`'s refusal of G2
            // counts: it keeps the old generation and reports there (13.5).
            const bool refused = reading.config_state == STATE_REFUSED;
            if (!counts && !(refused && process == "tagd")) {
                continue;
            }
            // `scada-tagd`'s state 2 is this apply's only if it appeared
            // during this observation, or a refusal record confirms it
            // (`g2_refused`): one an earlier refused commit of the same
            // `config_id` left would otherwise read as this one's (the
            // review of PR 258, S1).
            if (refused && process == "tagd" && !tagd_seen_other_) {
                tagd_unconfirmed_ = true;
                continue;
            }
            seen.elapsed_ms = static_cast<std::uint64_t>(
                std::max<std::int64_t>(elapsed(), 0));
            seen.refused = refused;
        }
    }

    // G2 refused (13.5): `scada-tagd` reported state 2 for this apply, or
    // no generation exists and a valid refusal record names the tag set of
    // `active`, with no generation still after the record was read.
    bool g2_refused(const std::string& config_hash) {
        const auto tagd = waited_.find("tagd");
        if (tagd != waited_.end() && tagd->second.refused) {
            g2_refused_ = true;
            return true;
        }
        if (tagd != waited_.end() && tagd_unconfirmed_ &&
            confirmed_by_record(config_hash)) {
            tagd->second.refused = true;
            tagd->second.elapsed_ms = static_cast<std::uint64_t>(
                std::max<std::int64_t>(elapsed(), 0));
            g2_refused_ = true;
            return true;
        }
        if (source_->generation_hash().has_value()) {
            return false;
        }
        RefusalReading reading =
            read_tagd_refusal(setup_->refused, config_hash);
        if (!reading.ignored.empty()) {
            refusal_ignored_ = std::move(reading.ignored);
        }
        if (!reading.record.has_value() ||
            source_->generation_hash().has_value()) {
            return false;
        }
        refusal_reason_ = std::move(reading.record->reason);
        g2_refused_ = true;
        return true;
    }

    // A valid refusal record of this boot for `config_hash`, written after
    // this apply started (`apply.json`'s `started_ms`): what confirms a
    // state 2 `scada-tagd` already showed when the observation began.
    bool confirmed_by_record(const std::string& config_hash) {
        RefusalReading reading =
            read_tagd_refusal(setup_->refused, config_hash);
        if (!reading.ignored.empty()) {
            refusal_ignored_ = std::move(reading.ignored);
        }
        if (!reading.record.has_value()) {
            return false;
        }
        const std::string& text = reading.record->time_ms;
        std::int64_t written = 0;
        const char* const last = std::to_address(text.end());
        const auto [end, error] =
            std::from_chars(std::to_address(text.begin()), last, written);
        if (error != std::errc() || end != last || written < started_ms_) {
            refusal_ignored_ =
                "the refusal record was written before this apply started";
            return false;
        }
        refusal_reason_ = std::move(reading.record->reason);
        return true;
    }

    [[nodiscard]] bool all_reported() const {
        return std::ranges::all_of(waited_, [](const auto& entry) {
            return entry.second.elapsed_ms.has_value();
        });
    }

    ReportSource* source_;
    ObserverClock* clock_;
    const ObserveSetup* setup_;
    std::map<std::string, Waited> waited_;
    std::int64_t start_ = 0;
    std::int64_t started_ms_ = 0;
    // `scada-tagd` was read with another `config_id` or state than this
    // apply's refusal; it showed that refusal before any such reading.
    bool tagd_seen_other_ = false;
    bool tagd_unconfirmed_ = false;
    std::uint64_t elapsed_ = 0;
    bool stopped_ = false;
    bool g2_refused_ = false;
    std::string refusal_reason_;
    std::string refusal_ignored_;
};

// The processes waited for: those of the tag set but the ones not
// installed.
Result<std::vector<std::string>> waited_processes(ReportSource& source,
                                                  const confstore::Store& store,
                                                  const ApplyRecord& record) {
    Result<std::vector<std::string>> processes =
        source.processes(store, record.version);
    if (!processes.ok()) {
        return processes.status();
    }
    const std::set<std::string> skipped(record.not_installed.begin(),
                                        record.not_installed.end());
    // `scada-tagd` is always installed: without it a result would come
    // with no report at all.
    if (skipped.contains("tagd")) {
        return TAGD_NOT_INSTALLED;
    }
    std::set<std::string> waited;
    for (const std::string& process : processes.value()) {
        if (!confstore::is_process_name(process)) {
            return BAD_PROCESSES;
        }
        if (!skipped.contains(process)) {
            waited.insert(process);
        }
    }
    return std::vector<std::string>(waited.begin(), waited.end());
}

}  // namespace

std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept {
    if (config_id.size() != confstore::DIGEST_TEXT_BYTES) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < config_id.size(); ++i) {
        const char chr = config_id[i];
        unsigned digit = 0;
        if (chr >= '0' && chr <= '9') {
            digit = static_cast<unsigned>(chr - '0');
        } else if (chr >= 'a' && chr <= 'f') {
            digit = static_cast<unsigned>(chr - 'a') + DECIMAL_DIGITS;
        } else {
            return std::nullopt;
        }
        if (i < ID_TAG_DIGITS) {
            value = value * HEX_BASE + digit;
        }
    }
    return value;
}

ObserverClock& system_observer_clock() noexcept {
    static SystemObserverClock clock;
    return clock;
}

Result<ObservedApply> observe_apply(const confstore::Store& store,
                                    const confstore::StoreLock& lock,
                                    ReportSource& source, ObserverClock& clock,
                                    const ObserveSetup& setup,
                                    const StoreOwner& owner, FileOps& ops) {
    try {
        if (const Status status = confstore::check_held(store, lock);
            !status.ok()) {
            return status;
        }
        const Result<std::optional<ApplyRecord>> started = started_apply(store);
        if (!started.ok()) {
            return started.status();
        }
        std::optional<ApplyRecord> found = started.value();
        if (!found.has_value()) {
            return NOTHING_TO_OBSERVE;
        }
        ApplyRecord record = std::move(*found);
        const Result<confstore::Version> version =
            store.open_version(record.version);
        if (!version.ok()) {
            return version.status();
        }
        const std::optional<std::uint64_t> config_tag =
            config_id_tag(version.value().meta.config_id);
        if (!config_tag.has_value()) {
            return BAD_PROCESSES;
        }
        const Result<std::vector<std::string>> waited =
            waited_processes(source, store, record);
        if (!waited.ok()) {
            return waited.status();
        }

        Observation observation(source, clock, setup);
        observation.run(waited.value(), *config_tag, record.kind,
                        version.value().meta.config_hash, record.started_ms);

        ObservedApply observed;
        observed.version = record.version;
        observed.kind = record.kind;
        observed.reports = observation.reports();
        observed.not_installed = record.not_installed;
        observed.elapsed_ms = observation.elapsed_ms();
        observed.stopped = observation.stopped();
        observed.refusal_reason = observation.refusal_reason();
        observed.refusal_ignored = observation.refusal_ignored();
        observed.previous = record.previous;

        record.reports = observed.reports;
        record.finished_ms = clock.now_ms();
        record.after_restart = setup.after_restart;
        if (observation.g2_was_refused() && record.previous.has_value()) {
            if (const Status status =
                    switch_back(store, lock, record, owner, ops);
                !status.ok()) {
                return status;
            }
            observed.result = ApplyState::FAILED;
            observed.switched_back_to = record.previous;
            return observed;
        }
        observed.result = observation.g2_was_refused()
                              ? ApplyState::FAILED
                              : observation.result(record.kind);
        record.state = observed.result;
        if (const Status status =
                record_apply_result(store, lock, record, owner, ops);
            !status.ok()) {
            return status;
        }
        return observed;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::optional<ObservedApply>> finish_earlier_apply(
    const confstore::Store& store, const confstore::StoreLock& lock,
    ReportSource& source, ObserverClock& clock, ObserveSetup setup,
    const StoreOwner& owner, FileOps& ops) {
    if (const Status status = confstore::check_held(store, lock);
        !status.ok()) {
        return status;
    }
    const Result<std::optional<ApplyRecord>> started = started_apply(store);
    if (!started.ok()) {
        return started.status();
    }
    if (!started.value().has_value()) {
        return std::optional<ObservedApply>();
    }
    // Its holder is gone: the window starts now (13.5 power-cut table), and
    // the time each process took is unknown.
    setup.start_steady_ms.reset();
    setup.times_known = false;
    Result<ObservedApply> observed =
        observe_apply(store, lock, source, clock, setup, owner, ops);
    if (!observed.ok()) {
        return observed.status();
    }
    return std::optional<ObservedApply>(std::move(observed).value());
}

}  // namespace scada::confcommit
