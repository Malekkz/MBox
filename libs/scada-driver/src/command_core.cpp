#include "command_core.h"

#include "command_link.h"
#include "fail_safe_budget.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/selection.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace scada::driver::detail {

namespace {

// A tag value as read, as a value of `type`, when it reads GOOD with no
// flag but LOCAL_TIME (#197); nothing otherwise. The rate's reference:
// TIME_UNCERTAIN fails it (ruling c59, D-362).
std::optional<TagValue> good_value(const TagReading& reading,
                                   tag::TagType type) noexcept {
    if (reading.code != SCADA_OK ||
        reading.value.type != static_cast<std::uint8_t>(type) ||
        reading.value.quality != SCADA_QUALITY_GOOD ||
        reference_flags(reading.value.quality_flags) != 0) {
        return std::nullopt;
    }
    switch (type) {
        case tag::TagType::BOOL:
            return bool_value(reading.value.value != 0);
        case tag::TagType::INT64:
            return int64_value(
                std::bit_cast<std::int64_t>(reading.value.value));
        case tag::TagType::UINT64:
            return uint64_value(reading.value.value);
        case tag::TagType::FLOAT64:
            return float64_value(std::bit_cast<double>(reading.value.value));
        case tag::TagType::STRING:
            break;
    }
    return std::nullopt;
}

// True when `target` reads GOOD with the value the device holds after the
// reference's write: its readback has caught up (reviews M3, NB1).
bool shows(const RateReference& reference, const TagReading& target,
           tag::TagType type) noexcept {
    const std::optional<TagValue> now = good_value(target, type);
    return now && compare_values(*now, reference.expected) == ValueOrder::EQUAL;
}

std::int64_t saturated_sum(std::int64_t left, std::int64_t right) noexcept {
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    if (left < 0) {
        left = 0;
    }
    if (right < 0) {
        right = 0;
    }
    return left > MAX - right ? MAX : left + right;
}

std::size_t total_capacity(std::span<OrderLink* const> links) noexcept {
    std::size_t total = 0;
    for (const OrderLink* link : links) {
        total += link->capacity();
    }
    return total;
}

}  // namespace

std::optional<std::uint32_t> order_generation(
    std::uint64_t generation) noexcept {
    if (generation == 0 ||
        generation > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(generation);
}

std::vector<CappedPendingWrites> capped_pending_writes(
    const CompiledConfig& config, std::span<OrderLink* const> links) {
    std::vector<CappedPendingWrites> capped;
    for (std::size_t channel = 0;
         channel < config.channels.size() && channel < links.size();
         ++channel) {
        const std::size_t wanted = config.channels[channel].max_pending_writes;
        const std::size_t capacity = links[channel]->capacity();
        if (wanted > capacity) {
            capped.push_back(CappedPendingWrites{
                .channel = channel, .wanted = wanted, .capacity = capacity});
        }
    }
    return capped;
}

bool reference_holds(const RateReference& reference, std::uint64_t epoch,
                     const TagReading& mode, const TagReading& target,
                     tag::TagType type, bool settling) noexcept {
    if (epoch != reference.epoch) {
        return false;  // a restart, a lost connection, another state
    }
    if (mode.code != SCADA_OK || mode.value.value != reference.mode_bits) {
        return false;  // the mode changed, or cannot be read
    }
    const std::optional<TagValue> now = good_value(target, type);
    return !now || settling ||
           compare_values(*now, reference.expected) == ValueOrder::EQUAL;
}

CommandCore::CommandCore(const CompiledConfig& config,
                         std::span<OrderLink* const> links, CommandReads& reads,
                         ResultPort& results)
    : config_(&config),
      links_(links.begin(), links.end()),
      once_(reads),
      results_(&results),
      slots_(total_capacity(links)) {
    std::size_t points = 0;
    std::size_t outputs = 0;
    for (const CompiledChannel& channel : config.channels) {
        auto& point_starts = first_point_.emplace_back();
        auto& output_starts = first_output_.emplace_back();
        for (std::uint32_t unit = 0; unit < channel.devices.size(); ++unit) {
            const CompiledDevice& device = channel.devices[unit];
            point_starts.push_back(points);
            output_starts.push_back(outputs);
            for (std::uint32_t out = 0; out < device.outputs.size(); ++out) {
                output_targets_.push_back(TargetRef{
                    .channel =
                        static_cast<std::uint32_t>(first_point_.size() - 1),
                    .device = unit,
                    .point = device.outputs[out].point,
                    .output = out});
            }
            for (const CompiledPoint& point : device.points) {
                const WriteLimits& limits = point.write_limits;
                if (limits.min_interval_ns > 0 || limits.max_per_day > 0) {
                    limiters_.emplace_back(WriteLimiter(limits));
                } else {
                    limiters_.emplace_back();
                }
            }
            points += device.points.size();
            outputs += device.outputs.size();
        }
    }
    references_.resize(outputs);
    pending_.resize(outputs, 0);
    selections_.resize(outputs);
    selection_ends_.resize(SELECTION_ENDS, 0);
    free_.reserve(slots_.size());
    for (std::size_t slot = slots_.size(); slot > 0; --slot) {
        free_.push_back(static_cast<std::uint32_t>(slot - 1));
    }
    retries_.reserve(RETRY_CAPACITY);
}

void CommandCore::add_target(std::uint32_t handle, TargetRef target) {
    // Once, at the start: never per READ_NOW (PR 219 S10).
    if (target.scanned) {
        // An input of local I/O; an output's line is never read back
        // (13.2). check_read_now refuses a wo point.
        target.read_now = target.output == NO_OUTPUT
                              ? std::optional<std::uint32_t>(0)
                              : std::nullopt;
    } else if (target.channel < config_->channels.size() &&
               target.device <
                   config_->channels[target.channel].devices.size()) {
        // One table per device, one pass over its plan (8a-2c-1): one call
        // per target would be quadratic in the plan.
        const CompiledDevice& device =
            config_->channels[target.channel].devices[target.device];
        auto [table, made] = read_now_tables_.try_emplace(
            std::pair{target.channel, target.device});
        if (made) {
            table->second =
                read_now_requests(device.plan, device.points.size());
        }
        target.read_now = target.point < table->second.size() &&
                                  table->second[target.point] != NO_READ_NOW
                              ? std::optional(table->second[target.point])
                              : std::nullopt;
    }
    targets_.insert_or_assign(handle, target);
}

std::size_t CommandCore::point_index(const TargetRef& target) const noexcept {
    return first_point_[target.channel][target.device] + target.point;
}

std::size_t CommandCore::output_index(const TargetRef& target) const noexcept {
    return first_output_[target.channel][target.device] + target.output;
}

std::int64_t CommandCore::readback_bound(
    const TargetRef& target) const noexcept {
    const CompiledChannel& channel = config_->channels[target.channel];
    const CompiledDevice& device = channel.devices[target.device];
    const CompiledPoint& point = device.points[target.point];
    if (point.rules.max_age_ns > 0) {
        return point.rules.max_age_ns;  // STALE after it (TD 5)
    }
    std::int64_t period_ns = 0;
    if (point.poll_group && *point.poll_group < channel.poll_groups.size()) {
        period_ns = channel.poll_groups[*point.poll_group].period_ns;
    }
    // A poll that times out is tried again `retries` times (CS 4.6).
    std::int64_t waits = period_ns;
    for (unsigned attempt = 0; attempt <= device.failure.retries; ++attempt) {
        waits = saturated_sum(waits, device.failure.timeout_ns);
    }
    return waits;
}

CommandCore::Resolved CommandCore::resolve(const TargetRef& target,
                                           std::int64_t now_ns) noexcept {
    Resolved found{};
    if (target.channel >= config_->channels.size() ||
        target.channel >= links_.size()) {
        return found;
    }
    const CompiledChannel& channel = config_->channels[target.channel];
    if (target.device >= channel.devices.size() ||
        target.device >= links_[target.channel]->devices()) {
        return found;
    }
    const CompiledDevice& device = channel.devices[target.device];
    if (target.point >= device.points.size()) {
        return found;
    }
    // The state and the epoch of one publication, read together (D-181):
    // the order carries the epoch with which its state was checked.
    const DeviceView::Seen seen =
        links_[target.channel]->device(target.device).seen();
    found.epoch = seen.epoch;
    std::optional<WriteLimiter>& limiter = limiters_[point_index(target)];
    found.check = CheckTarget{.device = &device,
                              .point = &device.points[target.point],
                              .state = seen.state,
                              .limiter = limiter ? &*limiter : nullptr,
                              .read_now = target.read_now};
    if (target.output == NO_OUTPUT || target.output >= device.outputs.size()) {
        return found;
    }
    const CompiledOutput& output = device.outputs[target.output];
    found.output = &output;
    found.check.output = &output;
    const std::size_t index = output_index(target);
    found.check.writes_pending = pending_[index] > 0;  // B2
    if (selections_[index].used) {
        // The read check 5 makes (Q4), and the epoch check 8 uses (B1).
        const SelectionEnd why =
            lapse(selections_[index], now_ns, once_.mode(output), found.epoch);
        if (why == SelectionEnd::NONE) {
            found.check.selection = selections_[index];
        } else {
            end_selection(index, why, now_ns);
        }
    }
    std::optional<RateReference>& reference = references_[index];
    if (!reference) {
        return found;
    }
    const tag::TagType type = found.check.point->rules.tag_type;
    const TagReading readback = once_.target(output);
    // An executed write waits for a readback updated after its outcome;
    // only that one, or any once the fallback is past, decides (NB2).
    const bool decided = !reference->unconfirmed ||
                         fresh_readback(*reference, readback) ||
                         !awaiting_readback(*reference, now_ns);
    const bool settling = pending_[index] > 0 || !decided;
    if (!reference_holds(*reference, found.epoch, once_.mode(output), readback,
                         type, settling)) {
        reference.reset();  // the first-write rule applies (D-150)
        return found;
    }
    if (reference->unconfirmed && decided &&
        shows(*reference, readback, type)) {
        reference->unconfirmed = false;
    }
    found.check.accepted = &reference->accepted;
    return found;
}

void CommandCore::abort_retiring(std::size_t source,
                                 const scada_write_request& request,
                                 std::int64_t wall_ns) noexcept {
    answer(
        source, request.request_id, request.expiry_mono_ns,
        Answer{.status = SCADA_RESULT_ABORTED, .reason = Reason::NOT_STARTED},
        wall_ns);
}

void CommandCore::take(std::size_t source, const scada_write_request& request,
                       std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    now_ns_ = now_ns;
    once_.forget();
    Resolved resolved{};
    TargetRef target{};
    const auto found = targets_.find(request.target_handle);
    if (found != targets_.end()) {
        target = found->second;
        resolved = resolve(target, now_ns);
    }
    const CheckOutcome outcome =
        check_request(request, resolved.check, once_, now_ns);
    const std::size_t made =
        apply_selection(request, target, resolved, outcome, now_ns);
    if (!outcome.order) {
        // A SELECT's OK that cannot be posted ends its selection (the
        // review of PR 229).
        answer(source, request.request_id, request.expiry_mono_ns,
               outcome.answer, wall_ns, made);
        return;
    }
    const bool read_now = request.operation == SCADA_OP_READ_NOW;
    // Check 9 reserved the write, but for a READ_NOW, which writes nothing.
    WriteLimiter* reserved = read_now ? nullptr : resolved.check.limiter;
    const std::uint32_t written =
        read_now || resolved.output == nullptr ? NO_OUTPUT : target.output;
    if (!dispatch(source, request, target, written, resolved.epoch, outcome,
                  reserved)) {
        if (reserved != nullptr) {
            reserved->release(request.expiry_mono_ns);
        }
        answer(source, request.request_id, request.expiry_mono_ns,
               Answer{.status = SCADA_RESULT_REJECTED, .reason = Reason::BUSY},
               wall_ns);
        return;
    }
    if (written != NO_OUTPUT) {
        // What the checks saw, read once (S5).
        // An executed write not shown yet stays unshown under the new
        // value: the device may still be on its way to it (M3).
        // Its bound stays too (NB1).
        const std::size_t index = output_index(target);
        std::optional<RateReference>& reference = references_[index];
        const bool unconfirmed = reference && reference->unconfirmed;
        const std::int64_t outcome_ns = reference ? reference->outcome_ns : 0;
        const std::int64_t until =
            reference ? reference->unconfirmed_until_ns : 0;
        const bool converted = resolved.output->kind == OutputKind::SETPOINT;
        reference = RateReference{
            .accepted = {.value = outcome.requested, .at_ns = now_ns},
            .expected = converted ? outcome.value.written : outcome.requested,
            .epoch = resolved.epoch,
            .mode_bits = once_.mode(*resolved.output).value.value,
            .unconfirmed = unconfirmed,
            .outcome_ns = outcome_ns,
            .unconfirmed_until_ns = until};
        ++pending_[index];
    }
}

bool CommandCore::dispatch(std::size_t source,
                           const scada_write_request& request,
                           const TargetRef& target, std::uint32_t output,
                           std::uint64_t epoch, const CheckOutcome& outcome,
                           WriteLimiter* limiter) noexcept {
    // Check 10 at `max_pending_writes`, never past the link's own capacity:
    // a reload that raised it keeps the link's size until the next
    // generation change; one that lowered it applies at once (the lead's
    // Q1 on 10b-2; D-214, D-217).
    OrderLink& link = *links_[target.channel];
    const std::size_t limit = std::min<std::size_t>(
        config_->channels[target.channel].max_pending_writes, link.capacity());
    if (free_.empty() || link.in_flight() >= limit) {
        return false;
    }
    const std::uint32_t slot = free_.back();
    const RawValue& raw = outcome.value.raw;
    OrderChoice choice{};
    // What a wo target's tag shows on OK (8.10; Q5): the value the device
    // holds for a setpoint (8.4), the requested state otherwise, as the
    // rate reference compares (S5).
    TagValue shown = outcome.requested;
    if (output != NO_OUTPUT) {
        const CompiledOutput& written = config_->channels[target.channel]
                                            .devices[target.device]
                                            .outputs[output];
        choice = order_choice(written, outcome.requested, raw);
        if (written.kind == OutputKind::SETPOINT) {
            shown = outcome.value.written;
        }
    }
    // A ticket of its own for each dispatch, never reused: an outcome ends
    // only the order it was posted for (the committee's MUST 8; D-181).
    const std::uint64_t ticket = ++last_ticket_;
    Order order{.request = request,
                .ticket = ticket,
                .epoch = epoch,
                .config_epoch = config_epoch_,
                .generation = generation_,
                .slot = slot,
                .device = target.device,
                .point = target.point,
                .output = output,
                .list = choice.list,
                .value = {.kind = raw.kind,
                          .width = choice.width,
                          .pattern = choice.pattern,
                          .number_i = raw.number_i,
                          .number_u = raw.number_u,
                          .number_f = raw.number_f,
                          .written = shown}};
    if (!link.admit(order)) {
        return false;
    }
    free_.pop_back();
    slots_[slot] = Slot{.used = true,
                        .source = source,
                        .request_id = request.request_id,
                        .ticket = ticket,
                        .expiry_ns = request.expiry_mono_ns,
                        .target = target,
                        .output = output,
                        .cell = order.cell,
                        .sequence = order.sequence,
                        .limiter = limiter};
    return true;
}

void CommandCore::collect(std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    now_ns_ = now_ns;
    Outcome outcome{};
    for (OrderLink* link : links_) {
        while (link->take_outcome(outcome)) {
            end(outcome, now_ns, wall_ns);
        }
    }
}

void CommandCore::end(const Outcome& outcome, std::int64_t now_ns,
                      std::int64_t wall_ns) noexcept {
    if (outcome.generation != generation_) {
        // Of an older generation: its ids restart at 0 and could name a
        // request of this one. Dropped and counted, never answered (DI
        // 9.2 step 7; D-213).
        stale_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (outcome.slot >= slots_.size()) {
        return;  // no slot of ours: a broken worker; nothing to answer
    }
    const Slot slot = slots_[outcome.slot];
    if (!slot.used || slot.ticket != outcome.ticket) {
        // Ended already, or the slot holds a later order: an outcome is
        // matched by its dispatch ticket, never by the request id (MUST 8).
        return;
    }
    slots_[outcome.slot].used = false;
    free_.push_back(outcome.slot);
    // Exactly one release or commit per order (D-150).
    if (slot.limiter != nullptr) {
        if (outcome.sent) {
            slot.limiter->commit(outcome.sent_ns, slot.expiry_ns);
        } else {
            slot.limiter->release(slot.expiry_ns);
        }
    }
    // Sent, whatever its status, it may have executed: an OK, a time-out
    // after the first byte, a PARTIAL, a refusal after a send. Only a write
    // of which nothing left resets the reference (the committee on 6b,
    // MUST 5; D-180).
    settle(slot, outcome.sent, outcome.last_sent_ns, now_ns);
    answer(slot.source, slot.request_id, slot.expiry_ns,
           Answer{.status = outcome.status,
                  .reason = static_cast<Reason>(outcome.reason),
                  .raw = outcome.raw},
           wall_ns);
}

void CommandCore::settle(const Slot& slot, bool sent, std::int64_t last_sent_ns,
                         std::int64_t now_ns) noexcept {
    if (slot.output == NO_OUTPUT) {
        return;  // a READ_NOW: no output, no reference (review M2)
    }
    TargetRef written = slot.target;
    written.output = slot.output;
    const std::size_t index = output_index(written);
    if (pending_[index] > 0) {
        --pending_[index];
    }
    std::optional<RateReference>& reference = references_[index];
    if (!reference) {
        return;
    }
    if (sent) {
        // The device has it, or soon will: the readback may lag (M3), by
        // a poll, its retries and a busy channel (NB2). A target updated
        // after the last step was sent (`last_sent_ns`, CLOCK_MONOTONIC as
        // the tag library's update time; strictly after) was read after
        // the write (the committee's Q4; D-181). The bound counts from the
        // outcome's reading, the later of the two.
        reference->unconfirmed = true;
        reference->outcome_ns = last_sent_ns;
        reference->unconfirmed_until_ns =
            saturated_sum(now_ns, readback_bound(written));
        return;
    }
    // A write not executed leaves the reference at what the device had:
    // the first-write rule again (D-150), unless another order of the
    // output may still execute, or an executed write is not shown yet.
    if (pending_[index] == 0 && !awaiting_readback(*reference, now_ns)) {
        reference.reset();
    }
}

std::size_t CommandCore::apply_selection(const scada_write_request& request,
                                         const TargetRef& target,
                                         const Resolved& resolved,
                                         const CheckOutcome& outcome,
                                         std::int64_t now_ns) noexcept {
    if (resolved.output == nullptr) {
        return NO_SELECTION;
    }
    const std::size_t index = output_index(target);
    if (outcome.ends_selection) {
        // Rule 3: its OPERATE, whatever the result, or its CANCEL.
        end_selection(index,
                      request.operation == SCADA_OP_CANCEL
                          ? SelectionEnd::CANCEL
                          : SelectionEnd::OPERATE,
                      now_ns);
    }
    if (!outcome.select) {
        return NO_SELECTION;
    }
    select(request, target, resolved, now_ns);
    return index;
}

void CommandCore::select(const scada_write_request& request,
                         const TargetRef& target, const Resolved& resolved,
                         std::int64_t now_ns) noexcept {
    const std::size_t index = output_index(target);
    // What check 5 read, kept so that a change ends it (Q4).
    const TagReading mode = once_.mode(*resolved.output);
    selections_[index] = Selection{
        .used = true,
        .request_id = request.request_id,
        .source = request.source,
        .user_id = request.user_id,
        .value_type = request.value_type,
        .value = request.value,
        .made_ns = now_ns,
        .until_ns = saturated_sum(now_ns, resolved.output->select_timeout_ns),
        .mode_changes = mode.value.change_count,
        .mode_value = mode.value.value,
        .epoch = resolved.epoch};
    ++selections_made_;
}

void CommandCore::end_selection(std::size_t output, SelectionEnd why,
                                std::int64_t now_ns) noexcept {
    if (output >= selections_.size() || !selections_[output].used) {
        return;
    }
    selections_[output].used = false;
    ++selection_ends_[static_cast<std::size_t>(why)];
    if (why != SelectionEnd::OPERATE && why != SelectionEnd::CANCEL &&
        selection_log_ != nullptr) {
        selection_log_->selection_ended(output, output_of(output), why, now_ns);
    }
}

const CompiledOutput& CommandCore::output_of(std::size_t index) const noexcept {
    const TargetRef& where = output_targets_[index];
    return config_->channels[where.channel]
        .devices[where.device]
        .outputs[where.output];
}

std::optional<std::int64_t> CommandCore::sweep(std::int64_t now_ns) noexcept {
    std::optional<std::int64_t> next;
    for (std::size_t index = 0; index < selections_.size(); ++index) {
        const Selection& selection = selections_[index];
        if (!selection.used) {
            continue;
        }
        const TargetRef& where = output_targets_[index];
        once_.forget();
        const std::uint64_t epoch =
            where.channel < links_.size() &&
                    where.device < links_[where.channel]->devices()
                ? links_[where.channel]->device(where.device).seen().epoch
                : selection.epoch + 1;  // no device: it cannot hold
        const SelectionEnd why =
            lapse(selection, now_ns, once_.mode(output_of(index)), epoch);
        if (why != SelectionEnd::NONE) {
            end_selection(index, why, now_ns);
            continue;
        }
        next = next ? std::min(*next, selection.until_ns) : selection.until_ns;
    }
    once_.forget();
    return next;
}

void CommandCore::clear_selections(std::int64_t now_ns) noexcept {
    for (std::size_t index = 0; index < selections_.size(); ++index) {
        end_selection(index, SelectionEnd::RELOAD, now_ns);
    }
}

std::optional<std::size_t> CommandCore::carried_output(
    const CommandCore& old, const CommandCarry& carry,
    std::size_t index) const noexcept {
    if (index >= old.output_targets_.size()) {
        return std::nullopt;
    }
    const TargetRef& was = old.output_targets_[index];
    if (was.channel >= carry.devices.size() ||
        was.device >= carry.devices[was.channel].size() ||
        was.output >= carry.devices[was.channel][was.device].outputs.size()) {
        return std::nullopt;
    }
    const CommandOutputMove& move =
        carry.devices[was.channel][was.device].outputs[was.output];
    if (move.channel >= config_->channels.size() ||
        move.device >= config_->channels[move.channel].devices.size() ||
        move.output >= config_->channels[move.channel]
                           .devices[move.device]
                           .outputs.size()) {
        return std::nullopt;
    }
    return output_index(TargetRef{
        .channel = move.channel, .device = move.device, .output = move.output});
}

void CommandCore::take_limiters(const CommandCore& old,
                                const CommandCarry& carry) noexcept {
    const std::size_t channels =
        std::min(old.config_->channels.size(), carry.devices.size());
    for (std::size_t channel = 0; channel < channels; ++channel) {
        const CompiledChannel& before = old.config_->channels[channel];
        const std::size_t devices =
            std::min(before.devices.size(), carry.devices[channel].size());
        for (std::size_t device = 0; device < devices; ++device) {
            const CommandDeviceMove& move = carry.devices[channel][device];
            if (move.channel >= config_->channels.size() ||
                move.device >= config_->channels[move.channel].devices.size()) {
                continue;
            }
            const std::size_t points = config_->channels[move.channel]
                                           .devices[move.device]
                                           .points.size();
            for (std::size_t point = 0; point < move.point_to.size(); ++point) {
                const std::uint32_t into = move.point_to[point];
                if (into >= points) {
                    continue;
                }
                const std::optional<WriteLimiter>& was =
                    old.limiters_[old.point_index(TargetRef{
                        .channel = static_cast<std::uint32_t>(channel),
                        .device = static_cast<std::uint32_t>(device),
                        .point = static_cast<std::uint32_t>(point)})];
                std::optional<WriteLimiter>& now =
                    limiters_[point_index(TargetRef{.channel = move.channel,
                                                    .device = move.device,
                                                    .point = into})];
                if (was && now) {
                    now->take_history(*was);
                }
            }
        }
    }
}

CommandCore::CarriedSlot CommandCore::carried_slot(
    const Slot& was, std::uint32_t index, const CommandCarry& carry) noexcept {
    const TargetRef& place = was.target;
    const CommandDeviceMove* move =
        place.channel < carry.devices.size() &&
                place.device < carry.devices[place.channel].size()
            ? &carry.devices[place.channel][place.device]
            : nullptr;
    CarriedSlot out{.slot = was};
    out.carried =
        move != nullptr && move->channel < config_->channels.size() &&
        move->device < config_->channels[move->channel].devices.size() &&
        index < slots_.size();
    if (!out.carried) {
        out.ends = true;
        return out;
    }
    const CompiledDevice& device =
        config_->channels[move->channel].devices[move->device];
    const std::uint32_t point =
        place.point < move->point_to.size() &&
                move->point_to[place.point] < device.points.size()
            ? move->point_to[place.point]
            : NOT_CARRIED;
    const CommandOutputMove* output =
        was.output != NO_OUTPUT && was.output < move->outputs.size()
            ? &move->outputs[was.output]
            : nullptr;
    // Checked under the old configuration and not runnable under the new
    // one (the lead's B2): a READ_NOW of a device that starts again, a
    // write whose output ends.
    out.ends = move->reset || point == NOT_CARRIED ||
               (was.output != NO_OUTPUT && (output == nullptr || output->ends));
    // An output on another device or channel now has another target: its
    // order ends, and only its link stays.
    const bool here = output != nullptr && output->channel == move->channel &&
                      output->device == move->device;
    out.slot.target = TargetRef{.channel = move->channel,
                                .device = move->device,
                                .point = point == NOT_CARRIED ? 0 : point,
                                .output = here ? output->output : NO_OUTPUT};
    out.slot.output = here ? output->output : NO_OUTPUT;
    std::optional<WriteLimiter>* limiter =
        point == NOT_CARRIED ? nullptr
                             : &limiters_[point_index(out.slot.target)];
    out.slot.limiter = was.limiter != nullptr && limiter != nullptr && *limiter
                           ? &**limiter
                           : nullptr;
    return out;
}

void CommandCore::take_slots(CommandCore& old, const CommandCarry& carry,
                             std::int64_t wall_ns) noexcept {
    for (Slot& slot : slots_) {
        slot.used = false;
    }
    for (std::uint32_t index = 0; index < old.slots_.size(); ++index) {
        const Slot was = old.slots_[index];
        old.slots_[index].used = false;
        if (!was.used) {
            continue;
        }
        const CarriedSlot moved = carried_slot(was, index, carry);
        if (moved.ends && old.links_[was.target.channel]->stop_claim(
                              was.cell, was.sequence)) {
            // Never sent: its reservation, which the new limiter took with
            // the point's history, is given back.
            if (moved.slot.limiter != nullptr) {
                moved.slot.limiter->release(was.expiry_ns);
            }
            answer(was.source, was.request_id, was.expiry_ns,
                   Answer{.status = SCADA_RESULT_ABORTED,
                          .reason = Reason::NOT_STARTED},
                   wall_ns);
        } else if (!moved.carried) {
            // No place in the new configuration: a plan that does not
            // pair, which `command_carry` refuses. Its outcome cannot be
            // matched, as at the end of the stop (9.3).
            ++unanswered_;
        } else {
            // A worker claimed it first, or it follows its names: its
            // outcome ends it as any other.
            slots_[index] = moved.slot;
        }
    }
    count_slots();
    old.free_.clear();
}

void CommandCore::count_slots() noexcept {
    free_.clear();
    std::fill(pending_.begin(), pending_.end(), 0U);
    for (std::size_t index = slots_.size(); index > 0; --index) {
        const Slot& slot = slots_[index - 1];
        if (!slot.used) {
            free_.push_back(static_cast<std::uint32_t>(index - 1));
        } else if (slot.output != NO_OUTPUT) {
            ++pending_[output_index(slot.target)];
        }
    }
}

void CommandCore::take_outputs(CommandCore& old, const CommandCarry& carry,
                               std::int64_t now_ns) noexcept {
    for (std::size_t index = 0; index < old.selections_.size(); ++index) {
        const std::optional<std::size_t> into =
            carried_output(old, carry, index);
        const Selection& selection = old.selections_[index];
        if (!into) {
            if (selection.used) {
                // Never in a plan that pairs: counted, with no output to
                // log it under.
                ++selection_ends_[static_cast<std::size_t>(
                    SelectionEnd::RELOAD)];
            }
            continue;
        }
        const TargetRef& was = old.output_targets_[index];
        const CommandOutputMove& move =
            carry.devices[was.channel][was.device].outputs[was.output];
        if (!move.ends) {
            // The rate's reference follows a kept output (D-150).
            references_[*into] = old.references_[index];
        }
        if (!selection.used) {
            continue;
        }
        selections_[*into] = selection;
        if (move.ends) {
            end_selection(*into, SelectionEnd::RELOAD, now_ns);
            continue;
        }
        // R-23: on the authority row, an AUTO selection the new entry
        // refuses ends; OPERATOR and REMOTE selections are unaffected. A
        // new panel input reads through its new handle, and fails closed
        // until it reads GOOD.
        if (move.authority && selection.source == SCADA_SOURCE_AUTO) {
            once_.forget();
            if (!auto_allowed(output_of(*into), once_)) {
                end_selection(*into, SelectionEnd::RELOAD, now_ns);
            }
        }
    }
    once_.forget();
}

void CommandCore::take_over(CommandCore& old, const CommandCarry& carry,
                            std::int64_t now_ns,
                            std::int64_t wall_ns) noexcept {
    now_ns_ = now_ns;
    // The counts first, so that the ends of this take-over add to them.
    selections_made_ = old.selections_made_;
    std::copy(old.selection_ends_.begin(), old.selection_ends_.end(),
              selection_ends_.begin());
    // Relaxed: counts for tags, ordering nothing.
    dropped_.store(old.dropped_.load(std::memory_order_relaxed),
                   std::memory_order_relaxed);
    stale_.store(old.stale_.load(std::memory_order_relaxed),
                 std::memory_order_relaxed);
    last_ticket_ = old.last_ticket_;
    generation_ = old.generation_;
    unanswered_ = old.unanswered_;
    posted_ = old.posted_;
    // The results held for a retry, before any answer of this take-over
    // can be held too; a SELECT's follows its output by name.
    retries_.clear();
    for (Retry held : old.retries_) {
        if (retries_.size() == retries_.capacity()) {
            dropped();
            continue;
        }
        if (held.selection != NO_SELECTION) {
            held.selection = carried_output(old, carry, held.selection)
                                 .value_or(NO_SELECTION);
        }
        retries_.push_back(held);
    }
    old.retries_.clear();
    // Uses the scan thread posted against the old limiters, before their
    // history is taken.
    old.take_fail_safe_uses();
    take_limiters(old, carry);
    take_fail_safe_grants(old, carry);
    next_grant_ = old.next_grant_;
    take_slots(old, carry, wall_ns);
    take_outputs(old, carry, now_ns);
}

WriteLimiter* CommandCore::limiter_of(std::uint32_t slot) noexcept {
    const FailSafeBudgets::Place& place = budgets_->place(slot);
    if (place.channel >= config_->channels.size()) {
        return nullptr;
    }
    std::optional<WriteLimiter>& limiter =
        limiters_[point_index(TargetRef{.channel = place.channel,
                                        .device = place.device,
                                        .point = place.point})];
    return limiter ? &*limiter : nullptr;
}

void CommandCore::take_fail_safe_uses() noexcept {
    if (budgets_ == nullptr) {
        return;
    }
    BudgetUse use{};
    while (budgets_->take_use(use)) {
        WriteLimiter* limiter = limiter_of(use.slot);
        if (limiter == nullptr) {
            continue;
        }
        if (use.sent) {
            limiter->commit(use.sent_ns, use.expiry_ns);
        } else {
            limiter->release(use.expiry_ns);
        }
    }
}

bool CommandCore::serve_fail_safe(std::int64_t now_ns) noexcept {
    if (budgets_ == nullptr) {
        return false;
    }
    bool waiting = false;
    // Every use first: a slot is asked for again only after its last use
    // was posted, so no grant can overtake a use (fail_safe_budget.h).
    take_fail_safe_uses();
    for (std::uint32_t slot = 0; slot < budgets_->size(); ++slot) {
        if (budgets_->state(slot) != BudgetSlot::WANTED) {
            continue;
        }
        WriteLimiter* limiter = limiter_of(slot);
        if (limiter == nullptr) {
            continue;  // never: a slot is made for a limited point
        }
        const std::int64_t expiry = next_grant_;
        if (limiter->reserve(now_ns, expiry)) {
            --next_grant_;
            if (between_reserve_and_grant_) {
                between_reserve_and_grant_(slot);  // a test's seam only
            }
            if (!budgets_->grant(slot, expiry)) {
                // The scan thread gave its wish back meanwhile.
                limiter->release(expiry);
            }
        } else if (limiter->spent_for_day(now_ns)) {
            (void)budgets_->spend(slot);
        } else {
            waiting = true;  // `min_interval`, or a request's reservation
        }
    }
    return waiting;
}

void CommandCore::take_fail_safe_grants(const CommandCore& old,
                                        const CommandCarry& carry) noexcept {
    if (old.budgets_ == nullptr) {
        return;
    }
    for (std::uint32_t slot = 0; slot < old.budgets_->size(); ++slot) {
        if (old.budgets_->state(slot) != BudgetSlot::GRANTED) {
            continue;
        }
        const std::int64_t expiry = old.budgets_->expiry(slot);
        const FailSafeBudgets::Place& was = old.budgets_->place(slot);
        if (was.channel >= carry.devices.size() ||
            was.device >= carry.devices[was.channel].size()) {
            continue;  // its point is gone, and its reservation with it
        }
        const CommandDeviceMove& device =
            carry.devices[was.channel][was.device];
        // Where its point's history, and so its reservation, went.
        WriteLimiter* limiter = nullptr;
        if (device.channel < config_->channels.size() &&
            was.point < device.point_to.size() &&
            device.point_to[was.point] != NOT_CARRIED) {
            std::optional<WriteLimiter>& kept = limiters_[point_index(
                TargetRef{.channel = device.channel,
                          .device = device.device,
                          .point = device.point_to[was.point]})];
            limiter = kept ? &*kept : nullptr;
        }
        const std::uint32_t moved =
            was.output < device.outputs.size() && budgets_ != nullptr &&
                    device.outputs[was.output].channel != NOT_CARRIED
                ? budgets_->slot_of(device.outputs[was.output].channel,
                                    device.outputs[was.output].device,
                                    device.outputs[was.output].output)
                : NO_BUDGET;
        if (moved != NO_BUDGET && limiter != nullptr) {
            budgets_->carry_grant(moved, expiry);
        } else if (limiter != nullptr) {
            limiter->release(expiry);  // no slot holds it any more
        }
    }
}

void CommandCore::stop_taking(std::int64_t now_ns,
                              std::int64_t wall_ns) noexcept {
    // What the workers answered is their answer (review M1).
    collect(now_ns, wall_ns);
    // Every order in flight is claimed for the stop (DI 10 step 2; D-181):
    // one still queued is never sent, and is answered ABORTED NOT_STARTED
    // (8.8; 9.2 step 2), once. One the worker claimed first is being
    // executed: the worker completes it and posts its outcome, which
    // `collect` answers as any other (DI 10 step 3).
    for (std::uint32_t index = 0; index < slots_.size(); ++index) {
        Slot& slot = slots_[index];
        if (!slot.used || !links_[slot.target.channel]->stop_claim(
                              slot.cell, slot.sequence)) {
            continue;
        }
        slot.used = false;
        free_.push_back(index);
        if (slot.limiter != nullptr) {
            slot.limiter->release(slot.expiry_ns);  // nothing was sent
        }
        settle(slot, false, 0, now_ns);
        answer(slot.source, slot.request_id, slot.expiry_ns,
               Answer{.status = SCADA_RESULT_ABORTED,
                      .reason = Reason::NOT_STARTED},
               wall_ns);
    }
}

void CommandCore::abandon(std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    stop_taking(now_ns, wall_ns);
    now_ns_ = now_ns;
    // The end of the stop: an order its worker still holds could not be
    // answered within the stop's budget (a worker stuck past it, or one
    // stalled). It stays unanswered, as 9.3 allows, and its reservation is
    // counted, as a write that may have been sent is (D-181).
    abandoning_ = true;
    for (std::uint32_t index = 0; index < slots_.size(); ++index) {
        Slot& slot = slots_[index];
        if (!slot.used) {
            continue;
        }
        slot.used = false;
        free_.push_back(index);
        ++unanswered_;
        if (slot.limiter != nullptr) {
            slot.limiter->commit(now_ns, slot.expiry_ns);
        }
    }
    // The results held for a retry get their one last post.
    for (const Retry& held : retries_) {
        if (results_->post(held.source, held.result) == SCADA_OK) {
            posted_ = true;
        } else {
            dropped();
            answer_lost(held.selection, held.result.request_id);
        }
    }
    retries_.clear();
}

void CommandCore::answer(std::size_t source, std::uint64_t request_id,
                         std::int64_t expiry_ns, const Answer& given,
                         std::int64_t wall_ns, std::size_t selection) noexcept {
    scada_write_result result{};
    result.request_id = request_id;
    result.status = given.status;
    result.protocol_error = protocol_error(given.reason, given.raw);
    result.completed_time_ns = wall_ns;
    post(source, expiry_ns, result, selection);
}

void CommandCore::post(std::size_t source, std::int64_t expiry_ns,
                       const scada_write_result& result,
                       std::size_t selection) noexcept {
    const int code = results_->post(source, result);
    if (code == SCADA_OK) {
        posted_ = true;
        return;
    }
    if (code == SCADA_E_FULL && !abandoning_ &&
        retries_.size() < retries_.capacity()) {
        retries_.push_back(Retry{.source = source,
                                 .expiry_ns = expiry_ns,
                                 .result = result,
                                 .selection = selection});
        return;
    }
    dropped();
    answer_lost(selection, result.request_id);
}

void CommandCore::answer_lost(std::size_t output,
                              std::uint64_t request_id) noexcept {
    // Its requester never learns the SELECT passed: its next SELECT would
    // meet its own selection, which nothing could name (the review of PR
    // 229). Only that selection: a later one of the output stays.
    if (output < selections_.size() && selections_[output].used &&
        selections_[output].request_id == request_id) {
        end_selection(output, SelectionEnd::ANSWER_LOST, now_ns_);
    }
}

void CommandCore::retry(std::int64_t now_ns) noexcept {
    now_ns_ = now_ns;
    std::size_t kept = 0;
    for (const Retry& held : retries_) {
        if (now_ns > held.expiry_ns) {
            dropped();  // not posted by the request's expiry (8.8)
            answer_lost(held.selection, held.result.request_id);
            continue;
        }
        const int code = results_->post(held.source, held.result);
        if (code == SCADA_OK) {
            posted_ = true;
            continue;
        }
        if (code != SCADA_E_FULL) {
            dropped();
            answer_lost(held.selection, held.result.request_id);
            continue;
        }
        retries_[kept] = held;
        ++kept;
    }
    retries_.resize(kept);
}

}  // namespace scada::driver::detail
