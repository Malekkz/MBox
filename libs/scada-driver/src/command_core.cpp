#include "command_core.h"

#include "command_link.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/identity.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace scada::driver::detail {

namespace {

// A tag value as read, as a value of `type`, when it reads GOOD with no
// flag but LOCAL_TIME (#197); nothing otherwise.
std::optional<TagValue> good_value(const TagReading& reading,
                                   tag::TagType type) noexcept {
    if (reading.code != SCADA_OK ||
        reading.value.type != static_cast<std::uint8_t>(type) ||
        reading.value.quality != SCADA_QUALITY_GOOD ||
        value_flags(reading.value.quality_flags) != 0) {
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

std::size_t total_capacity(std::span<OrderLink* const> links) noexcept {
    std::size_t total = 0;
    for (const OrderLink* link : links) {
        total += link->capacity();
    }
    return total;
}

}  // namespace

bool reference_holds(const RateReference& reference, std::uint64_t epoch,
                     const TagReading& mode, const TagReading& target,
                     tag::TagType type) noexcept {
    if (epoch != reference.epoch) {
        return false;  // a restart, a lost connection, another state
    }
    if (mode.code != SCADA_OK || mode.value.value != reference.mode_bits) {
        return false;  // the mode changed, or cannot be read
    }
    const std::optional<TagValue> now = good_value(target, type);
    return !now ||
           compare_values(*now, reference.accepted.value) == ValueOrder::EQUAL;
}

CommandCore::CommandCore(const CompiledConfig& config,
                         std::span<OrderLink* const> links, CommandReads& reads,
                         ResultPort& results)
    : config_(&config),
      links_(links.begin(), links.end()),
      reads_(&reads),
      results_(&results),
      slots_(total_capacity(links)) {
    std::size_t points = 0;
    std::size_t outputs = 0;
    for (const CompiledChannel& channel : config.channels) {
        auto& point_starts = first_point_.emplace_back();
        auto& output_starts = first_output_.emplace_back();
        for (const CompiledDevice& device : channel.devices) {
            point_starts.push_back(points);
            output_starts.push_back(outputs);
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
    free_.reserve(slots_.size());
    for (std::size_t slot = slots_.size(); slot > 0; --slot) {
        free_.push_back(static_cast<std::uint32_t>(slot - 1));
    }
    retries_.reserve(RETRY_CAPACITY);
}

void CommandCore::add_target(std::uint32_t handle, TargetRef target) {
    targets_.insert_or_assign(handle, target);
}

std::size_t CommandCore::point_index(const TargetRef& target) const noexcept {
    return first_point_[target.channel][target.device] + target.point;
}

std::size_t CommandCore::output_index(const TargetRef& target) const noexcept {
    return first_output_[target.channel][target.device] + target.output;
}

CheckTarget CommandCore::resolve(const TargetRef& target,
                                 const CompiledOutput*& output) noexcept {
    output = nullptr;
    if (target.channel >= config_->channels.size() ||
        target.channel >= links_.size()) {
        return {};
    }
    const CompiledChannel& channel = config_->channels[target.channel];
    if (target.device >= channel.devices.size() ||
        target.device >= links_[target.channel]->devices()) {
        return {};
    }
    const CompiledDevice& device = channel.devices[target.device];
    if (target.point >= device.points.size()) {
        return {};
    }
    const DeviceView& view = links_[target.channel]->device(target.device);
    std::optional<WriteLimiter>& limiter = limiters_[point_index(target)];
    CheckTarget check{.device = &device,
                      .point = &device.points[target.point],
                      .state = view.state(),
                      .limiter = limiter ? &*limiter : nullptr};
    if (target.output == NO_OUTPUT || target.output >= device.outputs.size()) {
        return check;
    }
    output = &device.outputs[target.output];
    check.output = output;
    std::optional<RateReference>& reference = references_[output_index(target)];
    if (reference) {
        if (reference_holds(*reference, view.epoch(), reads_->mode(*output),
                            reads_->target(*output),
                            check.point->rules.tag_type)) {
            check.accepted = &reference->accepted;
        } else {
            reference.reset();  // the first-write rule applies (D-150)
        }
    }
    return check;
}

void CommandCore::take(std::size_t source, const scada_write_request& request,
                       std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    CheckTarget check{};
    const CompiledOutput* output = nullptr;
    TargetRef target{};
    const auto found = targets_.find(request.target_handle);
    if (found != targets_.end()) {
        target = found->second;
        check = resolve(target, output);
    }
    const CheckOutcome outcome = check_request(request, check, *reads_, now_ns);
    if (!outcome.order) {
        answer(source, request.request_id, request.expiry_mono_ns,
               outcome.answer, wall_ns);
        return;
    }
    // Check 9 reserved the write, but for a READ_NOW, which writes nothing.
    WriteLimiter* reserved =
        request.operation == SCADA_OP_READ_NOW ? nullptr : check.limiter;
    if (!dispatch(source, request, target, outcome, reserved)) {
        if (reserved != nullptr) {
            reserved->release(request.expiry_mono_ns);
        }
        answer(source, request.request_id, request.expiry_mono_ns,
               Answer{.status = SCADA_RESULT_REJECTED, .reason = Reason::BUSY},
               wall_ns);
        return;
    }
    if (output != nullptr && request.operation != SCADA_OP_READ_NOW) {
        references_[output_index(target)] = RateReference{
            .accepted = {.value = outcome.requested, .at_ns = now_ns},
            .epoch = links_[target.channel]->device(target.device).epoch(),
            .mode_bits = reads_->mode(*output).value.value};
    }
}

bool CommandCore::dispatch(std::size_t source,
                           const scada_write_request& request,
                           const TargetRef& target, const CheckOutcome& outcome,
                           WriteLimiter* limiter) noexcept {
    if (free_.empty()) {
        return false;
    }
    const std::uint32_t slot = free_.back();
    const RawValue& raw = outcome.value.raw;
    const Order order{.request = request,
                      .generation = 0,
                      .slot = slot,
                      .device = target.device,
                      .point = target.point,
                      .output = request.operation == SCADA_OP_READ_NOW
                                    ? NO_OUTPUT
                                    : target.output,
                      .value = {.kind = raw.kind,
                                .width = raw.width,
                                .pattern = raw.pattern,
                                .number_i = raw.number_i,
                                .number_u = raw.number_u,
                                .number_f = raw.number_f}};
    if (!links_[target.channel]->admit(order)) {
        return false;
    }
    free_.pop_back();
    slots_[slot] = Slot{.used = true,
                        .source = source,
                        .request_id = request.request_id,
                        .expiry_ns = request.expiry_mono_ns,
                        .target = target,
                        .limiter = limiter};
    return true;
}

void CommandCore::collect(std::int64_t /*now_ns*/,
                          std::int64_t wall_ns) noexcept {
    Outcome outcome{};
    for (OrderLink* link : links_) {
        while (link->take_outcome(outcome)) {
            end(outcome, wall_ns);
        }
    }
}

void CommandCore::end(const Outcome& outcome, std::int64_t wall_ns) noexcept {
    if (outcome.slot >= slots_.size()) {
        return;  // no slot of ours: a broken worker; nothing to answer
    }
    const Slot slot = slots_[outcome.slot];
    if (!slot.used) {
        return;  // ended already: an outcome twice is a broken worker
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
    // A write not executed leaves the reference at what the device had:
    // the first-write rule again (D-150).
    if (slot.target.output != NO_OUTPUT &&
        (!outcome.sent || outcome.status != SCADA_RESULT_OK)) {
        const CompiledDevice& device =
            config_->channels[slot.target.channel].devices[slot.target.device];
        if (slot.target.output < device.outputs.size()) {
            references_[output_index(slot.target)].reset();
        }
    }
    answer(slot.source, slot.request_id, slot.expiry_ns,
           Answer{.status = outcome.status,
                  .reason = static_cast<Reason>(outcome.reason),
                  .raw = outcome.raw},
           wall_ns);
}

void CommandCore::abandon(std::int64_t wall_ns) noexcept {
    // Nothing of any order was sent before 6b: each is answered at once
    // (the lead's ruling on the 6a-2 design; D-151). Each gets one post.
    abandoning_ = true;
    for (std::uint32_t index = 0; index < slots_.size(); ++index) {
        Slot& slot = slots_[index];
        if (!slot.used) {
            continue;
        }
        slot.used = false;
        free_.push_back(index);
        if (slot.limiter != nullptr) {
            slot.limiter->release(slot.expiry_ns);  // nothing was sent
        }
        if (slot.target.output != NO_OUTPUT) {
            references_[output_index(slot.target)].reset();
        }
        answer(slot.source, slot.request_id, slot.expiry_ns,
               Answer{.status = SCADA_RESULT_ABORTED,
                      .reason = Reason::NOT_STARTED},
               wall_ns);
    }
    // The results held for a retry get their one last post.
    for (const Retry& held : retries_) {
        if (results_->post(held.source, held.result) == SCADA_OK) {
            posted_ = true;
        } else {
            dropped();
        }
    }
    retries_.clear();
}

void CommandCore::answer(std::size_t source, std::uint64_t request_id,
                         std::int64_t expiry_ns, const Answer& given,
                         std::int64_t wall_ns) noexcept {
    scada_write_result result{};
    result.request_id = request_id;
    result.status = given.status;
    result.protocol_error = protocol_error(given.reason, given.raw);
    result.completed_time_ns = wall_ns;
    post(source, expiry_ns, result);
}

void CommandCore::post(std::size_t source, std::int64_t expiry_ns,
                       const scada_write_result& result) noexcept {
    const int code = results_->post(source, result);
    if (code == SCADA_OK) {
        posted_ = true;
        return;
    }
    if (code == SCADA_E_FULL && !abandoning_ &&
        retries_.size() < retries_.capacity()) {
        retries_.push_back(
            Retry{.source = source, .expiry_ns = expiry_ns, .result = result});
        return;
    }
    dropped();
}

void CommandCore::retry(std::int64_t now_ns) noexcept {
    std::size_t kept = 0;
    for (const Retry& held : retries_) {
        if (now_ns > held.expiry_ns) {
            dropped();  // not posted by the request's expiry (8.8)
            continue;
        }
        const int code = results_->post(held.source, held.result);
        if (code == SCADA_OK) {
            posted_ = true;
            continue;
        }
        if (code != SCADA_E_FULL) {
            dropped();
            continue;
        }
        retries_[kept] = held;
        ++kept;
    }
    retries_.resize(kept);
}

}  // namespace scada::driver::detail
