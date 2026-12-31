// The fail-safe state machine of local outputs (driver interface contract
// 8.13.2 to 8.13.4; #287 slice 287-c; D-253). Review by a person:
// fail-safe output behaviour. A fail-safe write is taken without waiting
// for an audit record (8.13.5): the journal ring is best-effort, and a
// full ring is counted, never waited on.

#include "fail_safe.h"

#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace scada::driver::detail {

namespace {

// The order a condition's action sends for `output`, or null for `hold`
// (nothing is written). A generation change past its limit sends every
// output safe, `hold` ones included (CS 13.5, G6; D-253).
const OrderChoice* action_of(const CompiledOutput& output,
                             FailSafeCondition condition) noexcept {
    const OutputFailSafe& fail_safe = output.fail_safe;
    FailSafeAction action = FailSafeAction::HOLD;
    switch (condition) {
        case FailSafeCondition::SHUTDOWN:
            action = fail_safe.on_shutdown;
            break;
        case FailSafeCondition::GENERATION:
            action = FailSafeAction::SAFE;
            break;
        case FailSafeCondition::CONTROL_LOST:
            action = fail_safe.on_control_loss;
            break;
        case FailSafeCondition::NONE:
            break;
    }
    if (action == FailSafeAction::SAFE && fail_safe.safe.has_value()) {
        return &*fail_safe.safe;
    }
    if (action == FailSafeAction::RELEASE && fail_safe.release.has_value()) {
        return &*fail_safe.release;
    }
    return nullptr;
}

constexpr std::int64_t SEND_NOW_NS = std::numeric_limits<std::int64_t>::min();

}  // namespace

void RefusalHandover::publish(std::int64_t mono_ns, bool refused) noexcept {
    const auto stamp =
        static_cast<std::uint64_t>(std::max<std::int64_t>(mono_ns, 1));
    word_.store((stamp << 1U) | (refused ? 1U : 0U), std::memory_order_release);
}

bool RefusalHandover::refused_fresh(std::int64_t now,
                                    std::int64_t max_age_ns) const noexcept {
    const std::uint64_t word = word_.load(std::memory_order_acquire);
    if ((word & 1U) == 0) {
        return false;
    }
    const auto stamp = static_cast<std::int64_t>(word >> 1U);
    return now - stamp <= max_age_ns;
}

ControlRead judge_control(int code, const scada_proc_status_t& status,
                          bool refused_fresh) noexcept {
    if (code == SCADA_OK && status.down == 0) {
        return ControlRead::UP;
    }
    return refused_fresh ? ControlRead::NOT_KNOWN : ControlRead::DOWN;
}

void feed_refusal(RefusalHandover& handover, int code,
                  const scada_map_status& status,
                  std::int64_t mono_ns) noexcept {
    handover.publish(mono_ns, code == SCADA_OK && status.refused_now > 0);
}

ControlRead read_control(int code, const scada_proc_status_t& status,
                         const RefusalHandover& handover,
                         std::int64_t now) noexcept {
    return judge_control(code, status,
                         handover.refused_fresh(now, REFUSAL_MAX_AGE_NS));
}

FailSafeTable::FailSafeTable(std::span<const CompiledOutput* const> outputs,
                             std::int64_t grace_ns, std::int64_t attach_ns,
                             std::size_t journal_capacity)
    : rows_(outputs.size()),
      grace_ns_(grace_ns),
      attach_ns_(attach_ns),
      journal_(journal_capacity) {
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        rows_[i].output = outputs[i];
    }
}

void FailSafeTable::attach(std::int64_t now) noexcept {
    attach_ns_ = now;
    shutdown_ = false;
    generation_ = false;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        Row& row = rows_[i];
        row.grace_over = false;
        row.superseded = false;
        row.lost_armed = false;
        row.first_written = false;
        row.ending = false;
        row.condition = FailSafeCondition::NONE;
        set_state(static_cast<std::uint32_t>(i), row, FailSafeState::NONE, now);
    }
}

void FailSafeTable::shutdown(std::int64_t now) noexcept {
    shutdown_ = true;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        Row& row = rows_[i];
        if (row.condition != FailSafeCondition::SHUTDOWN) {
            enter(static_cast<std::uint32_t>(i), row,
                  FailSafeCondition::SHUTDOWN, now);
        }
    }
}

void FailSafeTable::end(std::uint32_t row_index, std::int64_t now) noexcept {
    Row& row = rows_[row_index];
    if (row.ending) {
        return;
    }
    row.ending = true;
    if (row.condition != FailSafeCondition::SHUTDOWN) {
        enter(row_index, row, FailSafeCondition::SHUTDOWN, now);
    }
}

void FailSafeTable::generation_limit(std::int64_t now) noexcept {
    generation_ = true;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        Row& row = rows_[i];
        if (row.condition < FailSafeCondition::GENERATION) {
            enter(static_cast<std::uint32_t>(i), row,
                  FailSafeCondition::GENERATION, now);
        }
    }
}

bool FailSafeTable::control_lost(Row& row, std::int64_t now,
                                 const FailSafeInput& input) const noexcept {
    if (input.control == ControlRead::UP) {
        row.grace_over = true;
    }
    const bool down =
        input.control == ControlRead::DOWN ||
        (input.control == ControlRead::NOT_KNOWN && NOT_KNOWN_IS_DOWN);
    if (!down || !mode_reads_auto(input.mode)) {
        // Rule 1 or 2 no longer holds: control lost ends, and a request
        // that superseded it stops counting.
        row.superseded = false;
        row.lost_armed = false;
        return false;
    }
    if (row.superseded) {
        // D-276 (the owner's ruling of 2026-12-09 on #287): a request holds
        // control lost off for the longer of `after` and the owner's
        // heartbeat timeout, then control lost may start again, unless a
        // newer request was accepted (which moved `superseded_ns`). In AUTO
        // the request comes from the controller judged down, so one stale
        // request must not hold the fail-safe off while it stays dead.
        const std::int64_t heartbeat = input.heartbeat_timeout_ns > 0
                                           ? input.heartbeat_timeout_ns
                                           : DEFAULT_SUPERSEDE_HEARTBEAT_NS;
        const std::int64_t hold =
            std::max(row.output->fail_safe.control_loss_after_ns, heartbeat);
        if (now - row.superseded_ns < hold) {
            return false;
        }
        // The hold has passed: `after` counts from the request, so control
        // lost holds at once (hold >= after).
        row.superseded = false;
        row.lost_armed = true;
        row.lost_since_ns = row.superseded_ns;
    }
    // Rule 3: the grace ends at the first UP after the attach, at the first
    // AUTO request accepted for the output (D-380), or after `grace_ns`,
    // whichever comes first.
    if (!row.grace_over && now - attach_ns_ < grace_ns_) {
        return false;
    }
    if (!row.lost_armed) {
        row.lost_armed = true;
        row.lost_since_ns = now;
    }
    // Rule 4.
    return now - row.lost_since_ns >=
           row.output->fail_safe.control_loss_after_ns;
}

void FailSafeTable::evaluate(std::uint32_t row_index, std::int64_t now,
                             const FailSafeInput& input) noexcept {
    Row& row = rows_[row_index];
    if (input.device_usable && !row.device_usable) {
        device_returned(row_index);
    }
    row.device_usable = input.device_usable;
    const bool lost = control_lost(row, now, input);
    FailSafeCondition condition = FailSafeCondition::NONE;
    if (shutdown_ || row.ending) {
        condition = FailSafeCondition::SHUTDOWN;
    } else if (generation_) {
        condition = FailSafeCondition::GENERATION;
    } else if (lost) {
        condition = FailSafeCondition::CONTROL_LOST;
    }
    if (condition != row.condition) {
        row.control = input.control;
        enter(row_index, row, condition, now);
    }
}

void FailSafeTable::enter(std::uint32_t index, Row& row,
                          FailSafeCondition condition,
                          std::int64_t now) noexcept {
    row.condition = condition;
    ++row.attempt;  // a write of the condition before is late (D-359)
    if (action_of(*row.output, condition) == nullptr) {
        // No condition, or its action is `hold`: any pending write is
        // dropped at once and nothing is written (8.13.3).
        set_state(index, row, FailSafeState::NONE, now);
        return;
    }
    // A new condition starts afresh: its first write goes at the next
    // boundary, with the configured interval and no refusal counted.
    row.refusals = 0;
    row.interval_ns = std::max<std::int64_t>(row.output->fail_safe.retry_ns, 1);
    row.next_send_ns = SEND_NOW_NS;
    row.first_written = false;
    set_state(index, row, FailSafeState::PENDING, now);
}

bool FailSafeTable::would_send(std::uint32_t row_index,
                               std::int64_t now) const noexcept {
    const Row& row = rows_[row_index];
    // A row that ends is sent whatever its device's last call said; its
    // first answer takes it out of PENDING, so it is sent once.
    return row.state == FailSafeState::PENDING &&
           (row.ending || (row.device_usable && now >= row.next_send_ns)) &&
           row.output->held.empty() &&
           action_of(*row.output, row.condition) != nullptr;
}

bool FailSafeTable::due(std::uint32_t row_index, std::int64_t now,
                        FailSafeWrite& out) noexcept {
    Row& row = rows_[row_index];
    // would_send holds the same test; the choice is checked here too, so
    // that the dereference below is guarded where it is made.
    const OrderChoice* choice = action_of(*row.output, row.condition);
    if (choice == nullptr || !would_send(row_index, now)) {
        return false;
    }
    out = FailSafeWrite{.row = row_index, .choice = *choice};
    // A caller that reports no result does not get the write again before
    // the interval.
    row.next_send_ns = now + row.interval_ns;
    if (!row.first_written) {
        row.first_written = true;
        journal(FailSafeRecord{.mono_ns = now,
                               .row = row_index,
                               .event = FailSafeEvent::FIRST_WRITE,
                               .from = row.state,
                               .to = row.state,
                               .condition = row.condition,
                               .control = row.control});
    }
    return true;
}

void FailSafeTable::result(std::uint32_t row_index, std::int64_t now,
                           HalWriteResult result) noexcept {
    Row& row = rows_[row_index];
    if (row.state != FailSafeState::PENDING) {
        return;
    }
    if (row.ending && result != HalWriteResult::OK) {
        // No second attempt: the line is released next.
        journal_not_applied(row_index, row, now);
        set_state(row_index, row, FailSafeState::FAILED, now);
        return;
    }
    switch (result) {
        case HalWriteResult::OK:
            set_state(row_index, row, FailSafeState::APPLIED, now);
            return;
        case HalWriteResult::NOT_WRITTEN:
            // Nothing was written: no refusal, never FAILED (13.5, 8.13.3).
            // Sent again after `failsafe_retry`, not doubled (only a timeout
            // doubles), or at once on a real return of the device (8.13.4;
            // the SCADA ruling on PR 349).
            row.next_send_ns =
                now + std::max<std::int64_t>(row.output->fail_safe.retry_ns, 1);
            return;
        case HalWriteResult::UNKNOWN:
            row.interval_ns =
                std::min(row.interval_ns * 2, FAILSAFE_MAX_INTERVAL_NS);
            break;
        case HalWriteResult::REFUSED:
            break;
    }
    ++row.refusals;
    const std::uint8_t most =
        std::max<std::uint8_t>(row.output->fail_safe.max_refusals, 1);
    if (row.refusals >= most) {
        set_state(row_index, row, FailSafeState::FAILED, now);
        return;
    }
    row.next_send_ns = now + row.interval_ns;
}

void FailSafeTable::device_returned(std::uint32_t row_index) noexcept {
    Row& row = rows_[row_index];
    if (row.state == FailSafeState::PENDING) {
        row.next_send_ns = SEND_NOW_NS;
    }
}

void FailSafeTable::level_unknown(std::uint32_t row_index,
                                  std::int64_t now) noexcept {
    Row& row = rows_[row_index];
    if (row.state != FailSafeState::APPLIED || row.ending) {
        return;
    }
    // As a condition that starts: no refusal counted, the configured
    // interval, and its next write journalled as a first one. It goes at
    // once when the device is usable again (`evaluate`, D-253).
    row.refusals = 0;
    row.interval_ns = std::max<std::int64_t>(row.output->fail_safe.retry_ns, 1);
    row.next_send_ns = SEND_NOW_NS;
    row.first_written = false;
    // One record, which says why, in place of set_state's STATE record;
    // the attempt moves as set_state's would, so that a helper's answer to a
    // write sent before is late (D-359, D-406).
    row.state = FailSafeState::PENDING;
    ++row.attempt;
    journal(FailSafeRecord{.mono_ns = now,
                           .row = row_index,
                           .event = FailSafeEvent::LEVEL_UNKNOWN,
                           .from = FailSafeState::APPLIED,
                           .to = FailSafeState::PENDING,
                           .condition = row.condition,
                           .control = row.control});
}

void FailSafeTable::carry(std::uint32_t row_index, const FailSafeTable& from,
                          std::uint32_t old_row, std::int64_t now) noexcept {
    if (row_index >= rows_.size() || old_row >= from.rows_.size()) {
        return;
    }
    Row& row = rows_[row_index];
    const Row& before = from.rows_[old_row];
    const CompiledOutput* const output = row.output;  // the new keys
    row = before;
    row.output = output;
    if (row.state != FailSafeState::APPLIED ||
        row.condition == FailSafeCondition::NONE) {
        return;
    }
    const OrderChoice* const was = action_of(*before.output, row.condition);
    const OrderChoice* const now_choice = action_of(*output, row.condition);
    const bool same =
        (was == nullptr && now_choice == nullptr) ||
        (was != nullptr && now_choice != nullptr &&
         was->list == now_choice->list && was->pattern == now_choice->pattern &&
         was->width == now_choice->width);
    if (same) {
        return;
    }
    if (now_choice == nullptr) {
        // Now `hold`: nothing to write, the line keeps its level; the
        // change is journalled, the row staying APPLIED.
        journal(FailSafeRecord{.mono_ns = now,
                               .row = row_index,
                               .event = FailSafeEvent::STATE,
                               .from = FailSafeState::APPLIED,
                               .to = FailSafeState::APPLIED,
                               .condition = row.condition,
                               .control = row.control});
        return;
    }
    // Another value: written once, as at the condition's start.
    row.refusals = 0;
    row.interval_ns = std::max<std::int64_t>(output->fail_safe.retry_ns, 1);
    row.next_send_ns = SEND_NOW_NS;
    row.first_written = false;
    set_state(row_index, row, FailSafeState::PENDING, now);
}

void FailSafeTable::reopened(std::uint32_t row_index, std::int64_t now,
                             bool opened_at_safe) noexcept {
    Row& row = rows_[row_index];
    if (row.state == FailSafeState::FAILED && !row.ending) {
        // Only at a reopen that succeeded, not at each failed retry (the
        // systems reviewer on #525): as a condition that starts.
        row.refusals = 0;
        row.interval_ns =
            std::max<std::int64_t>(row.output->fail_safe.retry_ns, 1);
        row.next_send_ns = SEND_NOW_NS;
        row.first_written = false;
        set_state(row_index, row, FailSafeState::PENDING, now);
    }
    if (!opened_at_safe) {
        return;
    }
    const FailSafeState from = row.state;
    const OrderChoice* const choice = action_of(*row.output, row.condition);
    const std::optional<OrderChoice>& safe = row.output->fail_safe.safe;
    if (from == FailSafeState::PENDING && !row.ending && choice != nullptr &&
        safe.has_value() && choice == &*safe) {
        // The open's safe level is the write: nothing is sent again at the
        // device's return.
        row.first_written = true;
        row.state = FailSafeState::APPLIED;
        ++row.attempt;  // as set_state's, without its STATE record (D-406)
    }
    // Whatever the row's state: the open moved the line, and nothing else
    // says why (#640, D-399).
    journal(FailSafeRecord{.mono_ns = now,
                           .row = row_index,
                           .event = FailSafeEvent::REOPEN,
                           .from = from,
                           .to = row.state,
                           .condition = row.condition,
                           .control = row.control});
}

void FailSafeTable::replaced(std::uint32_t row_index,
                             std::int64_t now) noexcept {
    const Row& row = rows_[row_index];
    journal(FailSafeRecord{.mono_ns = now,
                           .row = row_index,
                           .event = FailSafeEvent::REPLACED,
                           .from = row.state,
                           .to = row.state,
                           .condition = row.condition,
                           .control = row.control});
}

void FailSafeTable::limit_spent(std::uint32_t row_index,
                                std::int64_t now) noexcept {
    Row& row = rows_[row_index];
    if (row.state == FailSafeState::PENDING) {
        set_state(row_index, row, FailSafeState::FAILED, now);
    }
}

void FailSafeTable::order_accepted(std::uint32_t row_index, std::int64_t now,
                                   std::uint8_t source) noexcept {
    Row& row = rows_[row_index];
    if (source == SCADA_SOURCE_AUTO) {
        // The output may now hold a level its controller set: if that
        // controller is gone, no grace covers it (D-380).
        row.grace_over = true;
    }
    // Kept until rule 1 or 2 stops holding (the next `evaluate` clears it
    // if neither holds now), so that a request accepted in the cycle in
    // which control is first lost is written and the fail-safe write is not.
    row.superseded = true;
    row.superseded_ns = now;
    row.lost_armed = false;
    if (row.condition == FailSafeCondition::CONTROL_LOST) {
        enter(row_index, row, FailSafeCondition::NONE, now);
    }
}

void FailSafeTable::order_answered(std::uint32_t row_index,
                                   bool answered_ok) noexcept {
    if (!answered_ok) {
        rows_[row_index].superseded = false;
    }
}

bool FailSafeTable::refuses_orders(std::uint32_t row_index) const noexcept {
    const Row& row = rows_[row_index];
    return (row.condition == FailSafeCondition::SHUTDOWN ||
            row.condition == FailSafeCondition::GENERATION) &&
           action_of(*row.output, row.condition) != nullptr;
}

FailSafeState FailSafeTable::state(std::uint32_t row) const noexcept {
    return rows_[row].state;
}

FailSafeCondition FailSafeTable::condition(std::uint32_t row) const noexcept {
    return rows_[row].condition;
}

bool FailSafeTable::take_record(FailSafeRecord& out) noexcept {
    return journal_.pop(out);
}

void FailSafeTable::set_state(std::uint32_t index, Row& row, FailSafeState next,
                              std::int64_t now) noexcept {
    if (row.state == next) {
        return;
    }
    const FailSafeState from = row.state;
    row.state = next;
    ++row.attempt;  // a write of the state before is late (D-359)
    journal(FailSafeRecord{.mono_ns = now,
                           .row = index,
                           .event = FailSafeEvent::STATE,
                           .from = from,
                           .to = next,
                           .condition = row.condition,
                           .control = row.control});
}

bool FailSafeTable::not_applied(std::uint32_t row_index,
                                std::int64_t now) noexcept {
    const Row& row = rows_[row_index];
    if (row.state != FailSafeState::PENDING) {
        return false;
    }
    journal_not_applied(row_index, row, now);
    return true;
}

void FailSafeTable::journal_not_applied(std::uint32_t index, const Row& row,
                                        std::int64_t now) noexcept {
    journal(FailSafeRecord{.mono_ns = now,
                           .row = index,
                           .event = FailSafeEvent::NOT_APPLIED,
                           .from = row.state,
                           .to = row.state,
                           .condition = row.condition,
                           .control = row.control});
}

void FailSafeTable::late(std::uint32_t row_index, std::int64_t now,
                         HalWriteResult result) noexcept {
    if (result == HalWriteResult::NOT_WRITTEN) {
        return;  // nothing reached the line
    }
    const Row& row = rows_[row_index];
    journal(FailSafeRecord{.mono_ns = now,
                           .row = row_index,
                           .event = FailSafeEvent::LATE_WRITE,
                           .from = row.state,
                           .to = row.state,
                           .condition = row.condition,
                           .control = row.control});
}

void FailSafeTable::journal(const FailSafeRecord& record) noexcept {
    if (!journal_.push(record)) {
        unjournalled_.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace scada::driver::detail
