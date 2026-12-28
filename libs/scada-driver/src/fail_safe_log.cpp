#include "fail_safe_log.h"

#include "fail_safe.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scan_engine.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

std::string_view state_word(FailSafeState state) noexcept {
    switch (state) {
        case FailSafeState::NONE:
            return "none";
        case FailSafeState::APPLIED:
            return "applied";
        case FailSafeState::PENDING:
            return "pending";
        case FailSafeState::FAILED:
            return "failed";
    }
    return "unknown";
}

std::string_view condition_word(FailSafeCondition condition) noexcept {
    switch (condition) {
        case FailSafeCondition::NONE:
            return "none";
        case FailSafeCondition::CONTROL_LOST:
            return "control_lost";
        case FailSafeCondition::GENERATION:
            return "generation";
        case FailSafeCondition::SHUTDOWN:
            return "shutdown";
    }
    return "unknown";
}

std::string_view control_word(ControlRead control) noexcept {
    switch (control) {
        case ControlRead::UP:
            return "up";
        case ControlRead::DOWN:
            return "down";
        case ControlRead::NOT_KNOWN:
            return "not_known";
    }
    return "unknown";
}

std::string_view event_word(FailSafeEvent event) noexcept {
    switch (event) {
        case FailSafeEvent::STATE:
            return "state";
        case FailSafeEvent::FIRST_WRITE:
            return "first_write";
        case FailSafeEvent::NOT_APPLIED:
            return "not_applied";
        case FailSafeEvent::LATE_WRITE:
            return "late_write";
        case FailSafeEvent::LEVEL_UNKNOWN:
            return "level_unknown";
        case FailSafeEvent::REOPEN:
            return "reopen";
        case FailSafeEvent::REPLACED:
            return "replaced";
    }
    return "unknown";
}

namespace {

// The most fields of one journal record.
constexpr std::size_t MAX_RECORD_FIELDS = 8;

LogLevel level_of(const FailSafeRecord& record) noexcept {
    if (record.event == FailSafeEvent::NOT_APPLIED ||
        record.event == FailSafeEvent::LATE_WRITE ||
        record.event == FailSafeEvent::LEVEL_UNKNOWN) {
        return LogLevel::WARNING;
    }
    if (record.event == FailSafeEvent::STATE) {
        if (record.to == FailSafeState::FAILED) {
            return LogLevel::ERROR;
        }
        if (record.to == FailSafeState::PENDING) {
            return LogLevel::WARNING;
        }
    }
    return LogLevel::NOTICE;
}

std::string_view message_of(const FailSafeRecord& record) noexcept {
    switch (record.event) {
        case FailSafeEvent::STATE:
            return "output's fail-safe state changed";
        case FailSafeEvent::FIRST_WRITE:
            return "output's fail-safe write sent";
        case FailSafeEvent::NOT_APPLIED:
            return "output's fail-safe write not applied at the stop";
        case FailSafeEvent::LATE_WRITE:
            return "output's fail-safe write answered after its condition "
                   "changed: no current condition asked for it";
        case FailSafeEvent::LEVEL_UNKNOWN:
            return "output's channel went away: the level of its fail-safe "
                   "write is not known, and it is sent again at the reopen";
        case FailSafeEvent::REOPEN:
            return "output's level set by the reopen: its channel's open "
                   "requested it at its safe value";
        case FailSafeEvent::REPLACED:
            return "output's new line set by the hand-over: requested at its "
                   "safe value by its at_start";
    }
    return "output's fail-safe journal record";
}

}  // namespace

Result<std::unique_ptr<FailSafeLog>> FailSafeLog::create(
    const ScanEngine& engine, const Clock& clock) noexcept {
    try {
        return std::make_unique<FailSafeLog>(
            Key{}, clock, std::vector<bool>(engine.channel_count(), false));
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

void FailSafeLog::record(const ScanEngine& engine,
                         const FailSafeRecord& record) noexcept {
    if (log_ == nullptr) {
        return;
    }
    const CompiledOutput* output = engine.fail_safe_output(record.row);
    const std::string_view name =
        output != nullptr ? std::string_view(output->name) : std::string_view();
    try {
        const std::string mono = std::to_string(record.mono_ns);
        std::vector<LogField> fields;
        fields.reserve(MAX_RECORD_FIELDS);
        fields.push_back({"MESSAGE_ID", "io-failsafe"});
        fields.push_back({"OUTPUT", name});
        fields.push_back({"EVENT", event_word(record.event)});
        fields.push_back({"CONDITION", condition_word(record.condition)});
        if (record.event == FailSafeEvent::STATE ||
            record.event == FailSafeEvent::LEVEL_UNKNOWN ||
            record.event == FailSafeEvent::REOPEN ||
            record.event == FailSafeEvent::REPLACED) {
            fields.push_back({"FROM", state_word(record.from)});
            fields.push_back({"TO", state_word(record.to)});
        }
        if (record.condition == FailSafeCondition::CONTROL_LOST) {
            fields.push_back({"CONTROL", control_word(record.control)});
        }
        fields.push_back({"MONO_NS", mono});
        (void)log_->push(level_of(record), clock_->realtime_ns(),
                         message_of(record), std::span<const LogField>(fields));
    } catch (const std::bad_alloc&) {
        // The record is lost to the log; the journal's own count does not
        // see it, which the main thread's memory alarm covers.
        return;
    }
}

bool FailSafeLog::full() const noexcept {
    return log_ != nullptr && log_->full();
}

std::size_t FailSafeLog::drain(ScanEngine& engine) noexcept {
    // Half the queue at a look, so that a burst leaves room for the main
    // thread's other records.
    const std::size_t most =
        log_ == nullptr ? std::numeric_limits<std::size_t>::max()
                        : std::max<std::size_t>(log_->capacity() / 2, 1);
    std::size_t taken = 0;
    FailSafeRecord one{};
    while (taken < most && !full() && engine.take_fail_safe_record(one)) {
        ++taken;
        record(engine, one);
    }
    log_counts(engine);
    return taken;
}

std::size_t FailSafeLog::drain_last(ScanEngine& engine) noexcept {
    std::size_t taken = 0;
    FailSafeRecord one{};
    while (engine.take_fail_safe_record(one)) {
        ++taken;
        wait_for_room();
        record(engine, one);
    }
    wait_for_room();
    log_counts(engine);
    return taken;
}

void FailSafeLog::wait_for_room() noexcept {
    while (full() && waits_left_ > 0) {
        --waits_left_;
        const timespec pause{.tv_sec = 0, .tv_nsec = ROOM_WAIT_NS};
        (void)::nanosleep(&pause, nullptr);
    }
}

void FailSafeLog::log_counts(ScanEngine& engine) noexcept {
    if (full()) {
        return;  // at the next look: nothing is marked as logged
    }
    const std::uint64_t lost = engine.safe_unjournalled();
    if (lost > unjournalled_ && log_ != nullptr) {
        try {
            const std::string total = std::to_string(lost);
            const std::string fresh = std::to_string(lost - unjournalled_);
            (void)log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                             "fail-safe journal records lost: the ring was "
                             "full",
                             {{"MESSAGE_ID", "io-failsafe-unjournalled"},
                              {"COUNT", total},
                              {"NEW", fresh}});
        } catch (const std::bad_alloc&) {
            return;
        }
    }
    unjournalled_ = lost;
    for (std::size_t index = 0; index < disagrees_.size(); ++index) {
        const bool now = engine.hal_disagrees(index);
        if (now == disagrees_[index]) {
            continue;
        }
        if (full()) {
            return;
        }
        disagrees_[index] = now;
        if (log_ == nullptr) {
            continue;
        }
        const std::string_view channel = engine.channel_name(index);
        if (now) {
            (void)log_->push(LogLevel::WARNING, clock_->realtime_ns(),
                             "a write was not written although the channel "
                             "read usable",
                             {{"MESSAGE_ID", "io-hal-disagrees"},
                              {"CHANNEL", channel},
                              {"STATE", "start"}});
        } else {
            (void)log_->push(LogLevel::NOTICE, clock_->realtime_ns(),
                             "the HAL and the channel's state agree again",
                             {{"MESSAGE_ID", "io-hal-disagrees"},
                              {"CHANNEL", channel},
                              {"STATE", "end"}});
        }
    }
}

}  // namespace scada::driver::detail
