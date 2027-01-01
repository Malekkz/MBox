#include "scan_engine.h"

#include "scada/driver/reload.h"

#include "channel_end.h"
#include "channel_opener.h"
#include "command_link.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "system_tags.h"

#include "scada/common/panic.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/exchange.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/transport.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::driver::detail {

namespace {

// No companion inputs: a local point has none (CS annex B).
constexpr std::span<const CompanionInput> NO_COMPANIONS{};

// `slowest` = max(`slowest`, `value`), lock-free: the scan thread raises it
// and the main thread takes it (D-410). No system call.
SCADA_RT void keep_max(std::atomic<std::int64_t>& slowest,
                       std::int64_t value) noexcept {
    std::int64_t seen = slowest.load(std::memory_order_relaxed);
    while (value > seen && !slowest.compare_exchange_weak(
                               seen, value, std::memory_order_relaxed)) {
    }
}

// Whether the scan serves `device`: neither it nor its channel is disabled
// (3.5; #517).
SCADA_RT bool serves(const CompiledChannel& channel,
                     const CompiledDevice& device) noexcept {
    return channel.enabled && device.enabled;
}

// Whether an output of `device` targets point `point`.
bool targeted(const CompiledDevice& device, std::uint32_t point) {
    return std::any_of(device.outputs.begin(), device.outputs.end(),
                       [point](const CompiledOutput& output) {
                           return output.point == point;
                       });
}

}  // namespace

Status ScanEngine::add_fail_safe_rows(
    Channel& channel, std::uint32_t channel_index, std::uint32_t device,
    FailSafeBudgets* budgets, std::vector<const CompiledOutput*>& row_outputs) {
    const CompiledDevice& each = channel.served.compiled->devices[device];
    for (std::uint32_t output = 0; output < each.outputs.size(); ++output) {
        const CompiledOutput& out = each.outputs[output];
        // What the configuration disables has no fail-safe state (3.5,
        // D-334): no row, so no write, no `<output>.failsafe` and no
        // journal record, and the stop does not wait for it.
        if (!serves(*channel.served.compiled, each) ||
            out.point >= each.points.size() ||
            (!out.fail_safe.safe && !out.fail_safe.release)) {
            channel.row_of.push_back(NO_FAIL_SAFE_ROW);
            continue;
        }
        const auto row = static_cast<std::uint32_t>(row_outputs.size());
        channel.row_of.push_back(row);
        channel.rows.push_back(row);
        row_outputs.push_back(&out);
        places_.push_back(FailSafePlace{
            .channel = channel_index, .device = device, .output = output});
        // A row whose target is limited needs its budget, built for these
        // channels (D-272).
        const WriteLimits& limits = each.points[out.point].write_limits;
        std::uint32_t slot = NO_BUDGET;
        if (limits.min_interval_ns > 0 || limits.max_per_day > 0) {
            if (budgets == nullptr ||
                channel_index >= budgets->channels().size() ||
                &budgets->channels()[channel_index] !=
                    channel.served.compiled) {
                return Status{StatusCode::INVALID_ARGUMENT,
                              "a fail-safe output with write limits has no "
                              "budget"};
            }
            slot = budgets->slot_of(channel_index, device, output);
        }
        slot_of_row_.push_back(slot);
    }
    return Status{};
}

SCADA_RT void ScanEngine::set_device_state(Channel& channel,
                                           std::uint32_t device,
                                           DeviceStatus state) noexcept {
    if (device >= channel.local.devices.size()) {
        return;
    }
    LocalDevice& each = channel.local.devices[device];
    if (each.published && each.state == state) {
        return;
    }
    // The demotions the main thread logs (D-344).
    DeviceHealth& health = channel.health[device];
    if (state == DeviceStatus::DEMOTED) {
        health.count.fetch_add(1, std::memory_order_relaxed);
        health.demoted.store(true, std::memory_order_relaxed);
    } else if (each.state == DeviceStatus::DEMOTED) {
        health.demoted.store(false, std::memory_order_relaxed);
    }
    each.state = state;
    each.published = true;
    // Moved at every change, so that an order checked under one state is
    // refused at its execution under another (D-180, D-181; D-344).
    ++each.epoch;
    OrderLink* const link = channel.served.link;
    DeviceView* const view = link != nullptr && device < link->devices()
                                 ? &link->device(device)
                                 : nullptr;
    TagSink& tags = *channel.served.tags;
    // Better: the tag first, then the atomic that lets orders through.
    // Worse: the atomic first, so that check 8 stops orders before the tag
    // says why (D-344).
    if (state == DeviceStatus::RUNNING) {
        tags.device_state(device, state);
        if (view != nullptr) {
            view->publish(state, each.epoch);
        }
    } else {
        if (view != nullptr) {
            view->publish(state, each.epoch);
        }
        tags.device_state(device, state);
    }
}

SCADA_RT void ScanEngine::publish_devices(Channel& channel,
                                          DeviceStatus open) noexcept {
    const CompiledChannel& compiled = *channel.served.compiled;
    for (std::size_t device = 0; device < compiled.devices.size(); ++device) {
        set_device_state(channel, static_cast<std::uint32_t>(device),
                         serves(compiled, compiled.devices[device])
                             ? open
                             : DeviceStatus::DISABLED);
    }
}

void ScanEngine::prepare_local(Channel& channel) {
    // A device with an input point is read once per scan (#518, D-344).
    channel.local.devices.resize(channel.served.compiled->devices.size());
    for (const PointRef& ref : channel.points) {
        if (ref.input) {
            channel.local.devices[ref.device].requests_per_scan = 1;
        }
    }
    if (channel.state != nullptr) {
        channel.local.link = ChannelLink::CONNECTED;
        channel.local.connects = 1;
    }
}

void ScanEngine::prepare_link(Channel& channel) {
    const ScanChannel& served = channel.served;
    const std::size_t capacity = served.link->capacity();
    channel.pending.reserve(capacity);
    channel.reads.reserve(capacity);
    channel.held.reserve(capacity);
    channel.writes.reserve(capacity);
    channel.results.reserve(capacity);
    channel.batch.reserve(capacity);
    channel.batch_answered.reserve(capacity);
    channel.dropped.reserve(2 * capacity);
    // The scan thread raises the command thread's eventfd itself, once per
    // cycle (13.3, 0.16).
    served.link->set_deferred_wake(true);
}

void ScanEngine::publish_first() noexcept {
    for (Channel& channel : channels_) {
        const CompiledChannel& compiled = *channel.served.compiled;
        const DeviceStatus open = channel.state != nullptr
                                      ? DeviceStatus::RUNNING
                                      : DeviceStatus::CONNECTING;
        for (std::size_t device = 0; device < compiled.devices.size();
             ++device) {
            if (device < channel.local.devices.size() &&
                channel.local.devices[device].published) {
                continue;  // carried over: the old engine published it
            }
            set_device_state(channel, static_cast<std::uint32_t>(device),
                             serves(compiled, compiled.devices[device])
                                 ? open
                                 : DeviceStatus::DISABLED);
        }
    }
}

std::vector<EngineCarry> engine_carry(const ReloadPlan& plan,
                                      const CompiledConfig& old,
                                      const CompiledConfig& now) {
    std::vector<EngineCarry> carry(now.channels.size());
    for (const ChannelPlan& channel : plan.channels) {
        if (channel.new_index >= now.channels.size() ||
            channel.old_index >= old.channels.size()) {
            continue;
        }
        const CompiledChannel& after = now.channels[channel.new_index];
        const CompiledChannel& before = old.channels[channel.old_index];
        EngineCarry& each = carry[channel.new_index];
        each.old_channel = channel.old_index;
        // Each device's first point in its channel, in both versions.
        std::vector<std::uint32_t> first_new;
        std::vector<std::uint32_t> first_old;
        std::uint32_t total = 0;
        for (const CompiledDevice& device : after.devices) {
            first_new.push_back(total);
            total += static_cast<std::uint32_t>(device.points.size());
        }
        each.old_points.assign(total, NO_CARRY);
        each.old_devices.assign(after.devices.size(), NO_CARRY);
        std::uint32_t old_total = 0;
        for (const CompiledDevice& device : before.devices) {
            first_old.push_back(old_total);
            old_total += static_cast<std::uint32_t>(device.points.size());
        }
        for (const DevicePlan& device : channel.devices) {
            if (device.reset || device.enable != EnableChange::NONE ||
                device.new_index >= first_new.size() ||
                device.old_index >= first_old.size()) {
                continue;  // starts as at a start
            }
            each.old_devices[device.new_index] = device.old_index;
            const std::size_t old_points =
                before.devices[device.old_index].points.size();
            for (std::size_t point = 0;
                 point < device.point_from.size() &&
                 point < after.devices[device.new_index].points.size();
                 ++point) {
                const std::uint32_t from = device.point_from[point];
                if (from < old_points) {
                    each.old_points[first_new[device.new_index] + point] =
                        first_old[device.old_index] + from;
                }
            }
        }
    }
    return carry;
}

void ScanEngine::carry_from(const ScanEngine& old,
                            std::span<const EngineCarry> carry) noexcept {
    const std::size_t count = std::min(carry.size(), channels_.size());
    for (std::size_t index = 0; index < count; ++index) {
        const EngineCarry& each = carry[index];
        if (each.old_channel >= old.channels_.size()) {
            continue;
        }
        Channel& channel = channels_[index];
        const Channel& before = old.channels_[each.old_channel];
        channel.local.link = before.local.link;
        channel.local.connects = before.local.connects;
        channel.local.requests = before.local.requests;
        channel.local.write_calls = before.local.write_calls;
        channel.local.periods = before.local.periods;
        carry_devices(channel, before, each);
        const std::size_t points =
            std::min(each.old_points.size(), channel.states.size());
        for (std::size_t point = 0; point < points; ++point) {
            const std::uint32_t from = each.old_points[point];
            if (from >= before.states.size()) {
                continue;
            }
            channel.states[point] = before.states[from];
            channel.written[point] = before.written[from];
        }
        carry_rows(old, channel, before, each);
    }
    // The grace is not started again by a reload (SCADA): the old table's
    // attach time is kept.
    if (table_ != nullptr && old.table_ != nullptr) {
        table_->carry_attach(*old.table_);
    }
}

std::uint32_t ScanEngine::row_at_point(const Channel& channel,
                                       std::uint32_t point) noexcept {
    const CompiledChannel& compiled = *channel.served.compiled;
    for (std::uint32_t device = 0; device < compiled.devices.size() &&
                                   device < channel.first_point.size();
         ++device) {
        const CompiledDevice& each = compiled.devices[device];
        for (std::uint32_t output = 0; output < each.outputs.size(); ++output) {
            if (channel.first_point[device] + each.outputs[output].point ==
                point) {
                return row_of(channel, device, output);
            }
        }
    }
    return NO_FAIL_SAFE_ROW;
}

void ScanEngine::carry_devices(Channel& channel, const Channel& before,
                               const EngineCarry& each) noexcept {
    const CompiledChannel& compiled = *channel.served.compiled;
    const CompiledChannel& was = *before.served.compiled;
    for (std::size_t device = 0; device < compiled.devices.size() &&
                                 device < channel.local.devices.size();
         ++device) {
        // By the plan's pairing; with none, by the device's name.
        std::size_t from = before.local.devices.size();
        if (!each.old_devices.empty()) {
            if (device < each.old_devices.size()) {
                from = each.old_devices[device];
            }
        } else {
            for (std::size_t old_device = 0;
                 old_device < was.devices.size() &&
                 old_device < before.local.devices.size();
                 ++old_device) {
                if (was.devices[old_device].name ==
                    compiled.devices[device].name) {
                    from = old_device;
                }
            }
        }
        if (from >= before.local.devices.size()) {
            continue;  // starts as at a start
        }
        // Its own: what the new configuration reads of it.
        const std::uint64_t per_scan =
            channel.local.devices[device].requests_per_scan;
        channel.local.devices[device] = before.local.devices[from];
        channel.local.devices[device].requests_per_scan = per_scan;
    }
}

void ScanEngine::carry_rows(const ScanEngine& old, const Channel& channel,
                            const Channel& before,
                            const EngineCarry& each) noexcept {
    if (table_ == nullptr || old.table_ == nullptr) {
        return;
    }
    const std::int64_t now = clock_->monotonic_ns();
    const CompiledChannel& compiled = *channel.served.compiled;
    for (std::uint32_t device = 0; device < compiled.devices.size(); ++device) {
        const CompiledDevice& outputs = compiled.devices[device];
        for (std::uint32_t output = 0; output < outputs.outputs.size();
             ++output) {
            const std::size_t point =
                channel.first_point[device] + outputs.outputs[output].point;
            if (point >= each.old_points.size() ||
                each.old_points[point] == NO_CARRY) {
                continue;  // a new output: a new row
            }
            const std::uint32_t row = row_of(channel, device, output);
            const std::uint32_t old_row =
                row_at_point(before, each.old_points[point]);
            if (row != NO_FAIL_SAFE_ROW && old_row != NO_FAIL_SAFE_ROW) {
                table_->carry(row, *old.table_, old_row, now);
            }
        }
    }
}

Result<std::unique_ptr<ScanEngine>> ScanEngine::create(
    const Hal& hal, std::span<const ScanChannel> channels, const Clock& clock,
    const FailSafeSettings& fail_safe, bool publish) noexcept {
    try {
        auto engine = std::make_unique<ScanEngine>(Key{}, hal, clock);
        const std::int64_t now = clock.monotonic_ns();
        std::size_t largest = 0;
        // The outputs of the fail-safe rows, in row order (D-272).
        std::vector<const CompiledOutput*> row_outputs;
        engine->channels_.reserve(channels.size());
        engine->counters_ = std::vector<Counters>(channels.size());
        std::size_t devices = 0;
        for (const ScanChannel& served : channels) {
            devices += served.compiled == nullptr
                           ? 0
                           : served.compiled->devices.size();
        }
        engine->health_ = std::vector<DeviceHealth>(devices);
        std::size_t next_health = 0;
        for (const ScanChannel& served : channels) {
            if (served.compiled == nullptr || served.tags == nullptr ||
                served.host == nullptr) {
                return Status{
                    StatusCode::INVALID_ARGUMENT,
                    "a scanned channel has no compiled form, sink or host"};
            }
            Channel& channel = engine->channels_.emplace_back();
            channel.served = served;
            // A disabled channel is never read or written, even if it was
            // handed an open state (3.5).
            channel.state = served.compiled->enabled ? served.state : nullptr;
            channel.counters = &engine->counters_[engine->channels_.size() - 1];
            channel.health =
                std::span<DeviceHealth>(engine->health_)
                    .subspan(next_health, served.compiled->devices.size());
            next_health += served.compiled->devices.size();
            const CompiledChannel& compiled = *served.compiled;
            const auto channel_index =
                static_cast<std::uint32_t>(engine->channels_.size() - 1);
            for (std::uint32_t device = 0; device < compiled.devices.size();
                 ++device) {
                const CompiledDevice& each = compiled.devices[device];
                channel.first_point.push_back(
                    static_cast<std::uint32_t>(channel.points.size()));
                channel.first_output.push_back(
                    static_cast<std::uint32_t>(channel.row_of.size()));
                const Status rows =
                    engine->add_fail_safe_rows(channel, channel_index, device,
                                               fail_safe.budgets, row_outputs);
                if (!rows.ok()) {
                    return rows;
                }
                for (std::uint32_t point = 0; point < each.points.size();
                     ++point) {
                    const bool served_point = serves(compiled, each);
                    channel.points.push_back(PointRef{
                        .device = device,
                        .point = point,
                        .input = served_point && !targeted(each, point),
                        .served = served_point});
                    channel.delivered_in.push_back(0);
                    channel.written.emplace_back();
                    PointState& state = channel.states.emplace_back();
                    const tag::TagType type = each.points[point].rules.tag_type;
                    init_point_state(state, type);
                    reset_point_state(state, type, now);
                }
            }
            largest = std::max(largest, channel.points.size());
            prepare_local(channel);
            channel.safe_writes.reserve(channel.rows.size());
            channel.safe_results.reserve(channel.rows.size());
            channel.safe_rows.reserve(channel.rows.size());
            channel.safe_attempts.reserve(channel.rows.size());
            channel.safe_shown.reserve(channel.rows.size());
            channel.safe_expiry.reserve(channel.rows.size());
            if (served.link != nullptr) {
                prepare_link(channel);
            }
        }
        // Only a channel whose open succeeded runs (D-265): each device's
        // state, unless a rebuild publishes it later (publish_first).
        if (publish) {
            engine->publish_first();
        }
        engine->samples_.resize(largest);
        engine->budgets_ = fail_safe.budgets;
        engine->table_ = std::make_unique<FailSafeTable>(
            row_outputs, fail_safe.grace_ns, now,
            fail_safe.journal_capacity != 0
                ? fail_safe.journal_capacity
                : fail_safe_journal_capacity(row_outputs.size()));
        // 8 is no state: the first cycle writes every `<output>.failsafe`.
        engine->shown_.assign(row_outputs.size(), NOT_SHOWN);
        engine->published_ =
            std::vector<std::atomic<std::uint8_t>>(row_outputs.size());
        engine->end_rows_.assign(row_outputs.size(), 0);
        std::size_t outputs = 0;
        for (Channel& channel : engine->channels_) {
            channel.first_uncertain = outputs;
            outputs += channel.row_of.size();
        }
        engine->uncertain_ = std::vector<std::atomic<std::uint64_t>>(outputs);
        return engine;
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

SCADA_RT void ScanEngine::scan() noexcept {
    OrderLink* posted = nullptr;
    // This cycle's number (13.1's window, D-410); one writer, this thread.
    cycles_.store(cycles_.load(std::memory_order_relaxed) + 1,
                  std::memory_order_relaxed);
    take_fail_safe_requests(clock_->monotonic_ns());
    for (Channel& channel : channels_) {
        if (cycle_channel(channel)) {
            posted = channel.served.link;
        }
    }
    // A grant asked for wakes the command thread too (D-272), through any
    // link: every link holds the command thread's one eventfd.
    if (posted == nullptr && budget_asked_) {
        for (const Channel& channel : channels_) {
            if (channel.served.link != nullptr) {
                posted = channel.served.link;
                break;
            }
        }
    }
    budget_asked_ = false;
    publish_stop();
    // One wake after the last outcome of the cycle is stored, and none
    // without an outcome or a grant asked for (13.3, 0.16). Every link
    // holds its own copy of the command thread's one eventfd, so any link
    // that posted wakes it.
    if (posted != nullptr) {
        if (posted->wake_command() != 0) {
            wake_errors_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

SCADA_RT bool ScanEngine::cycle_channel(Channel& channel) noexcept {
    adopt(channel);
    const bool took = take_orders(channel, clock_->monotonic_ns());
    if (channel.moving) {
        return moving_cycle(channel, clock_->monotonic_ns()) || took;
    }
    // A helper channel's calls go through its mailbox (13.1; D-359).
    if (channel.on_helper) {
        return helper_cycle(channel) || took;
    }
    const bool wrote = fail_safe_cycle(channel, clock_->monotonic_ns());
    const bool read = scan_channel(channel);
    start_move(channel);
    return took || wrote || read;
}

SCADA_RT void ScanEngine::start_move(Channel& channel) noexcept {
    ChannelSlot* const slot = channel.served.slot;
    // A channel the cycle ended (GONE) keeps the rule's verdict for its
    // reopen. One with no slot has no main thread to move it, and one with
    // no mailbox no way to its helper: the opener gives every channel both,
    // so only a test's channel stays.
    if (!channel.move_due || channel.state == nullptr || slot == nullptr ||
        channel.served.mailbox == nullptr) {
        return;
    }
    channel.move_due = false;
    channel.moving = true;
    // The cycle's orders were written and left `pending`; what waits there
    // now is picked by the helper's first exchange.
    channel.batch.clear();
    channel.dropped.clear();
    // After the last call on the state: the main thread's from here on.
    slot->moving();
}

SCADA_RT void ScanEngine::finish_move(Channel& channel) noexcept {
    const ChannelSlot& slot = *channel.served.slot;
    if (slot.status() != OpenStatus::OPEN) {
        return;  // still MOVING: the main thread's next poll answers it
    }
    channel.moving = false;
    channel.counters->slow_rule_armed.store(false, std::memory_order_relaxed);
    if (!slot.on_helper()) {
        // No helper could be had: on the scan thread again, never moved.
        channel.movable = false;
        channel.counters->movable.store(false, std::memory_order_relaxed);
        return;
    }
    // Not a take-over: the devices, their epochs and the points' states
    // stay as they are, and nothing is published (D-410).
    channel.on_helper = true;  // start_move moved only a channel with one
    channel.stall_after_ns = slot.call_bound_ns() + HELPER_STALL_MARGIN_NS;
    channel.stalled = false;
}

SCADA_RT bool ScanEngine::moving_cycle(Channel& channel,
                                       std::int64_t now) noexcept {
    bool posted = sweep_pending(channel, now);
    posted |= expire_reads(channel, now);
    // Measured in time, as on a helper with an exchange out (8.13): a write
    // that falls due goes at the helper's first exchange.
    evaluate_rows(channel, now);
    publish_fail_safe_states(channel);
    check_staleness(channel, now);
    return posted;
}

SCADA_RT bool ScanEngine::expire_reads(Channel& channel,
                                       std::int64_t now) noexcept {
    if (channel.served.link == nullptr) {
        return false;
    }
    bool posted = false;
    std::size_t index = 0;
    while (index < channel.reads.size()) {
        const Order& order = channel.reads[index];
        if (now < order.request.expiry_mono_ns) {
            ++index;
            continue;
        }
        const Answer expired =
            judge_step(0, 1, StepEnd::EXPIRED, DecodeResult{}).answer;
        posted |=
            channel.served.link->refuse(order, expired.status, expired.reason);
        // Within the capacity: no allocation.
        channel.reads.erase(channel.reads.begin() +
                            static_cast<std::ptrdiff_t>(index));
    }
    return posted;
}

SCADA_RT void ScanEngine::evaluate_rows(Channel& channel,
                                        std::int64_t now) noexcept {
    const bool usable = channel.state != nullptr && channel.hal_ok;
    for (const std::uint32_t row : channel.rows) {
        const FailSafePlace& place = places_[row];
        FailSafeRead read{};
        channel.served.host->fail_safe_read(place.device, place.output, now,
                                            read);
        table_->evaluate(
            row, now,
            FailSafeInput{.mode = read.mode,
                          .control = read.control,
                          .device_usable = usable,
                          .heartbeat_timeout_ns = read.heartbeat_timeout_ns});
    }
}

ScanCounts ScanEngine::counts(std::size_t index) const noexcept {
    if (index >= channels_.size()) {
        return {};
    }
    const Counters& counters = *channels_[index].counters;
    return ScanCounts{
        .reads = counters.reads.load(std::memory_order_relaxed),
        .read_failures = counters.read_failures.load(std::memory_order_relaxed),
        .slow_calls = counters.slow_calls.load(std::memory_order_relaxed),
        .scan_slow_calls =
            counters.scan_slow_calls.load(std::memory_order_relaxed),
        .scan_slow_unarmed =
            counters.scan_slow_unarmed.load(std::memory_order_relaxed),
        .stray_samples = counters.stray_samples.load(std::memory_order_relaxed),
        .missing_samples =
            counters.missing_samples.load(std::memory_order_relaxed),
        .orders_written =
            counters.orders_written.load(std::memory_order_relaxed),
        .write_failures =
            counters.write_failures.load(std::memory_order_relaxed),
        .safe_writes = counters.safe_writes.load(std::memory_order_relaxed),
        .safe_failures = counters.safe_failures.load(std::memory_order_relaxed),
        .gone = counters.gone.load(std::memory_order_relaxed),
        .helper_stalls = counters.helper_stalls.load(std::memory_order_relaxed),
        .helper_stalled =
            counters.helper_stalled.load(std::memory_order_relaxed),
        .cycles = cycles_.load(std::memory_order_relaxed),
        .move_wanted = counters.move_wanted.load(std::memory_order_relaxed),
        .move_window_cycles =
            counters.move_window_cycles.load(std::memory_order_relaxed),
        .slow_rule_armed =
            counters.slow_rule_armed.load(std::memory_order_relaxed),
        .movable = counters.movable.load(std::memory_order_relaxed),
        .move_refused = counters.move_refused.load(std::memory_order_relaxed)};
}

SCADA_RT void ScanEngine::note_call(Channel& channel,
                                    std::int64_t duration_ns) noexcept {
    if (duration_ns <= SLOW_HAL_CALL_NS) {
        return;
    }
    channel.counters->slow_calls.fetch_add(1, std::memory_order_relaxed);
    // A helper's calls may sleep on a bus: the rule and the record are the
    // scan thread's (D-410).
    if (channel.on_helper) {
        return;
    }
    channel.counters->scan_slow_calls.fetch_add(1, std::memory_order_relaxed);
    keep_max(channel.counters->slow_max_ns, duration_ns);
    if (!(slow_rule_armed_ && channel.movable)) {
        // The stored `slow_rule_armed`'s condition, at this call (#685): a
        // kept channel's calls and those after a failed move count here.
        channel.counters->scan_slow_unarmed.fetch_add(
            1, std::memory_order_relaxed);
    }
    if (!slow_rule_armed_ || !(channel.movable || channel.kept)) {
        return;
    }
    // The window holds the last SLOW_CALLS_TO_MOVE slow calls, oldest
    // first; each call counts, two in one cycle as two (13.1: "calls").
    const std::uint64_t cycle = cycles_.load(std::memory_order_relaxed);
    std::array<std::uint64_t, SLOW_CALLS_TO_MOVE>& window = channel.slow_at;
    std::shift_left(window.begin(), window.end(), 1);
    window.back() = cycle;
    channel.slow_seen = std::min(channel.slow_seen + 1, window.size());
    if (channel.slow_seen < window.size() ||
        cycle - window.front() >= SLOW_WINDOW_CYCLES) {
        return;
    }
    if (!channel.movable) {
        // It serves an output: never moved (D-411). The main thread notes
        // the refusal once.
        channel.counters->move_refused.store(true, std::memory_order_relaxed);
        return;
    }
    if (!channel.move_due) {
        // Stored before MOVING's release: the main thread's record reads it.
        channel.counters->move_window_cycles.store(cycle - window.front(),
                                                   std::memory_order_relaxed);
        channel.counters->move_wanted.store(true, std::memory_order_relaxed);
        channel.move_due = true;
    }
}

std::int64_t ScanEngine::take_slow_max_ns(std::size_t index) noexcept {
    return index < channels_.size()
               ? channels_[index].counters->slow_max_ns.exchange(
                     0, std::memory_order_relaxed)
               : 0;
}

void ScanEngine::keep_slow_max_ns(std::size_t index,
                                  std::int64_t slowest) noexcept {
    if (index < channels_.size()) {
        keep_max(channels_[index].counters->slow_max_ns, slowest);
    }
}

Demotions ScanEngine::demotions(std::size_t index,
                                std::size_t device) const noexcept {
    if (index >= channels_.size() ||
        device >= channels_[index].local.devices.size()) {
        return {};
    }
    const DeviceHealth& health = channels_[index].health[device];
    return Demotions{.demoted = health.demoted.load(std::memory_order_relaxed),
                     .count = health.count.load(std::memory_order_relaxed)};
}

std::optional<SampleKindFault> ScanEngine::sample_kind(
    std::size_t index, std::size_t device) const noexcept {
    if (index >= channels_.size() ||
        device >= channels_[index].local.devices.size()) {
        return std::nullopt;
    }
    const std::uint64_t first = channels_[index].health[device].first_kind.load(
        std::memory_order_relaxed);
    if (first == 0) {
        return std::nullopt;
    }
    constexpr std::uint64_t KIND_MASK = (std::uint64_t{1} << KIND_BITS) - 1;
    return SampleKindFault{
        .point = static_cast<std::uint32_t>((first >> KIND_BITS) - 1),
        .kind = static_cast<RawKind>(first & KIND_MASK)};
}

bool ScanEngine::hal_disagrees(std::size_t index) const noexcept {
    return index < channels_.size() &&
           channels_[index].counters->disagrees.load(std::memory_order_relaxed);
}

FailSafeState ScanEngine::fail_safe_state(std::uint32_t row) const noexcept {
    if (row >= published_.size()) {
        return FailSafeState::NONE;
    }
    return static_cast<FailSafeState>(
        published_[row].load(std::memory_order_acquire));
}

SCADA_RT void ScanEngine::adopt(Channel& channel) noexcept {
    // A disabled channel is never opened, and its points keep 9.1's
    // NOT_INIT (3.5): not the COMM_FAIL of one that could not be opened.
    if (channel.moving) {
        finish_move(channel);
        return;
    }
    if (channel.state != nullptr || !channel.served.compiled->enabled) {
        return;
    }
    ChannelSlot* const slot = channel.served.slot;
    HalChannelState* const state = slot != nullptr ? slot->state() : nullptr;
    if (state == nullptr) {
        // Not open: never tried or FAILED is COMM_FAIL, ABSENT is 5.2's
        // ABSENT; written once per change of the slot's status (13.5). A
        // state given back (GONE) and an ABSENT retry show alike: end_gone
        // wrote them ABSENT already.
        const OpenStatus raw =
            slot != nullptr ? slot->status() : OpenStatus::FAILED;
        const OpenStatus status =
            raw == OpenStatus::GONE ? OpenStatus::ABSENT : raw;
        if (status != channel.shown_open) {
            fail_unopened(channel, status);
            channel.shown_open = status;
        }
        return;
    }
    // Taken over (13.5): from this cycle on the channel is read and
    // written. `at_start` was applied in the open itself. The take-over is
    // a reopen's when the open was one, as the opener handed it over: after
    // a GONE, and also after a failed open at LEVEL or a GONE while the
    // lines were held across a generation change (D-351). A state handed
    // from the previous generation (D-404) was neither opened nor written:
    // its outputs keep their targets, seeded before this take-over.
    const TakeOver take_over = slot->take_over();
    if (channel.gone) {
        // A reopen after the device came back (13.5; D-346): each point's
        // input state starts again, as at an attach; its tag stays ABSENT
        // until the first read that delivers it.
        const std::int64_t now = clock_->monotonic_ns();
        for (std::uint32_t index = 0; index < channel.points.size(); ++index) {
            const PointRef ref = channel.points[index];
            const CompiledPoint& point =
                channel.served.compiled->devices[ref.device].points[ref.point];
            reset_point_state(channel.states[index], point.rules.tag_type, now);
        }
        channel.gone = false;
    }
    channel.state = state;
    // A helper channel needs its mailbox; without one it is not served,
    // and the opener's placement guarantees one (D-359).
    channel.on_helper = slot->on_helper() && channel.served.mailbox != nullptr;
    channel.stall_after_ns = slot->call_bound_ns() + HELPER_STALL_MARGIN_NS;
    // 13.1's slow-call rule (D-410): for a scan-thread channel not placed
    // there explicitly, while the scan's rule is armed.
    channel.movable = slot->movable();
    channel.kept = slot->kept();
    channel.counters->movable.store(channel.movable, std::memory_order_relaxed);
    channel.counters->slow_rule_armed.store(
        slow_rule_armed_ && channel.movable && !channel.on_helper,
        std::memory_order_relaxed);
    channel.stalled = false;
    channel.hal_ok = true;
    channel.shown_open = OpenStatus::OPEN;
    slot->adopt();
    channel.local.link = ChannelLink::CONNECTED;
    ++channel.local.connects;
    for (LocalDevice& device : channel.local.devices) {
        device.points_absent = 0;
    }
    // Before RUNNING is published: a requester that sees it finds the
    // outputs' rows and targets settled, and the main thread their counts.
    if (take_over == TakeOver::REOPEN) {
        reopen_outputs(channel, *slot);
    } else {
        if (take_over == TakeOver::HANDED) {
            show_seeds(channel, *slot);
        }
        show_found(channel, *slot);
    }
    publish_devices(channel, DeviceStatus::RUNNING);
    // The rows see the device usable at this cycle's evaluation: that edge
    // is the device's return (D-253), so a write still due goes now; one
    // the reopen took (reopen_outputs) is APPLIED and is not sent again.
}

SCADA_RT void ScanEngine::reopen_outputs(Channel& channel,
                                         const ChannelSlot& slot) noexcept {
    const CompiledChannel& compiled = *channel.served.compiled;
    const std::int64_t now = clock_->monotonic_ns();
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    for (std::uint32_t device = 0; device < compiled.devices.size(); ++device) {
        const CompiledDevice& each = compiled.devices[device];
        if (!serves(compiled, each)) {
            continue;  // never requested: nothing of it changed (3.5)
        }
        for (std::uint32_t output = 0; output < each.outputs.size(); ++output) {
            const CompiledOutput& out = each.outputs[output];
            // The one rule the backend applied to the open (hal.h).
            const bool at_safe = opens_at_safe(out, OpenKind::REOPEN);
            if (const std::uint32_t row = row_of(channel, device, output);
                row != NO_FAIL_SAFE_ROW) {
                table_->reopened(row, now, at_safe);
            }
            if (at_safe) {
                // As an OK write of the safe value (0.16's tag rules).
                settle_point(channel, device, out.point, HalWriteResult::OK,
                             out.fail_safe.safe_shown);
                continue;
            }
            // Its level is the one the open found, or not known.
            if (!show_level(channel, slot, device, out)) {
                show_not_init(channel, device, out.point);
            }
            // A held output was never driven by this process (W1): its
            // level was never one it set, so no reopen of it is counted.
            if (out.held.empty()) {
                uncertain_[channel.first_uncertain +
                           channel.first_output[device] + output]
                    .fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    tags.delivery_ends();
    publish_fail_safe_states(channel);
}

SCADA_RT void ScanEngine::show_found(Channel& channel,
                                     const ChannelSlot& slot) noexcept {
    // The open at START holds an output without a level of its own at the
    // level it found (13.4; D-411), and a hand-over does so for an output
    // that is new. A kept output's line was not opened: nothing found.
    const CompiledChannel& compiled = *channel.served.compiled;
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    for (std::uint32_t device = 0; device < compiled.devices.size(); ++device) {
        const CompiledDevice& each = compiled.devices[device];
        if (!serves(compiled, each)) {
            continue;
        }
        for (const CompiledOutput& output : each.outputs) {
            (void)show_level(channel, slot, device, output);
        }
    }
    tags.delivery_ends();
}

SCADA_RT bool ScanEngine::show_level(Channel& channel, const ChannelSlot& slot,
                                     std::uint32_t device,
                                     const CompiledOutput& output) noexcept {
    const LineLevel found =
        slot.found(channel.first_point[device] + output.point);
    if (found == LineLevel::NOT_KNOWN) {
        return false;
    }
    const std::optional<TagValue> value = value_at_level(
        channel.served.compiled->devices[device].points[output.point], output,
        found == LineLevel::HIGH);
    if (!value.has_value()) {
        return false;
    }
    // As after an OK write (8.10): UNCERTAIN with LOCAL_TIME, never GOOD. It
    // is not the value written last: nothing of this process set it.
    settle_point(channel, device, output.point, HalWriteResult::OK, *value);
    return true;
}

SCADA_RT void ScanEngine::show_seeds(Channel& channel,
                                     ChannelSlot& slot) noexcept {
    // Handed over (D-404): each output kept shows its target as it was,
    // value and quality, and its line keeps the value written last; no
    // record, nothing written. An output with no seed is new (REPLACE or a
    // new line), requested by its `at_start` in `reconfigure_channel` as at
    // a START: where that set its line to its safe value, one `replaced`
    // record says so (the SCADA review of PR 663; 0.59), and the target
    // shows it as an OK write; `hold` set nothing and records nothing.
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    const std::span<std::optional<OutputSeed>> seeds = slot.seeds();
    const std::size_t points = std::min(seeds.size(), channel.states.size());
    const CompiledChannel& compiled = *channel.served.compiled;
    const std::int64_t now = clock_->monotonic_ns();
    for (std::uint32_t device = 0; device < compiled.devices.size(); ++device) {
        const CompiledDevice& each = compiled.devices[device];
        if (!serves(compiled, each)) {
            continue;
        }
        for (std::uint32_t output = 0; output < each.outputs.size(); ++output) {
            const CompiledOutput& out = each.outputs[output];
            const std::size_t index = channel.first_point[device] + out.point;
            if (index >= points || seeds[index].has_value() ||
                !opens_at_safe(out, OpenKind::START)) {
                continue;
            }
            if (const std::uint32_t row = row_of(channel, device, output);
                row != NO_FAIL_SAFE_ROW) {
                table_->replaced(row, now);
            }
            settle_point(channel, device, out.point, HalWriteResult::OK,
                         out.fail_safe.safe_shown);
        }
    }
    for (std::uint32_t index = 0; index < points; ++index) {
        std::optional<OutputSeed>& seed = seeds[index];
        if (!seed.has_value()) {
            continue;
        }
        const OutputSeed taken = *seed;
        seed.reset();
        channel.written[index] = taken.written;
        const PointRef ref = channel.points[index];
        if (taken.shown == OutputSeed::Shown::NOT_KNOWN) {
            show_not_init(channel, ref.device, ref.point);
            continue;
        }
        const CompiledDevice& device =
            channel.served.compiled->devices[ref.device];
        const auto output = std::ranges::find(device.outputs, ref.point,
                                              &CompiledOutput::point);
        if (taken.shown == OutputSeed::Shown::SAFE &&
            output != device.outputs.end()) {
            // As an OK write of the safe value (0.16's tag rules), as a
            // reopen at it shows it (reopen_outputs).
            settle_point(channel, ref.device, ref.point, HalWriteResult::OK,
                         output->fail_safe.safe_shown);
            continue;
        }
        channel.states[index] = taken.state;
        const PointState& state = channel.states[index];
        processed_ = ProcessedSample{
            .write_tag = true,
            .tag = TagWrite{.value = state.value,
                            .quality = state.quality,
                            .flags = state.flags,
                            .source_time_ns = state.source_time_ns}};
        write(channel, index);
    }
    tags.delivery_ends();
    publish_fail_safe_states(channel);
}

SCADA_RT void ScanEngine::show_not_init(Channel& channel, std::uint32_t device,
                                        std::uint32_t point_index) noexcept {
    const CompiledPoint& point =
        channel.served.compiled->devices[device].points[point_index];
    if (!point.rules.has_tag) {
        return;
    }
    const std::uint32_t index = channel.first_point[device] + point_index;
    PointState& state = channel.states[index];
    // The line was requested as it was: its level is not known, and after
    // a device reset it is likely the chip's power-on default, not what
    // this process last wrote. BAD with NOT_INIT, as before any write, so
    // that no old level is shown (the SCADA review of PR 596; D-351); the
    // next OK write settles it as any write does.
    reset_point_state(state, point.rules.tag_type, clock_->monotonic_ns());
    state.source_time_ns = clock_->realtime_ns();
    processed_ = ProcessedSample{
        .write_tag = true,
        .tag = TagWrite{.value = state.value,
                        .quality = state.quality,
                        .flags = state.flags,
                        .source_time_ns = state.source_time_ns}};
    write(channel, index);
}

std::uint64_t ScanEngine::uncertain_reopens(std::size_t index,
                                            std::size_t output) const noexcept {
    if (index >= channels_.size() || output >= output_count(index)) {
        return 0;
    }
    return uncertain_[channels_[index].first_uncertain + output].load(
        std::memory_order_relaxed);
}

std::string_view ScanEngine::output_name(std::size_t index,
                                         std::size_t output) const noexcept {
    if (index >= channels_.size()) {
        return {};
    }
    const Channel& channel = channels_[index];
    const CompiledChannel& compiled = *channel.served.compiled;
    for (std::uint32_t device = 0; device < compiled.devices.size(); ++device) {
        const std::size_t first = channel.first_output[device];
        const std::size_t count = compiled.devices[device].outputs.size();
        if (output >= first && output < first + count) {
            return compiled.devices[device].outputs[output - first].name;
        }
    }
    return {};
}

SCADA_RT void ScanEngine::fail_unopened(Channel& channel,
                                        OpenStatus status) noexcept {
    const RawSample failed{.outcome = status == OpenStatus::ABSENT
                                          ? driver::Outcome::ABSENT
                                          : driver::Outcome::COMM_FAIL};
    const SampleTimes times{.receive_time_ns = clock_->realtime_ns(),
                            .receive_mono_ns = clock_->monotonic_ns()};
    TagSink& tags = *channel.served.tags;
    // `points_absent` (11.1): every point the scan serves, while ABSENT.
    for (LocalDevice& device : channel.local.devices) {
        device.points_absent = 0;
    }
    tags.delivery_begins();
    // Every point, outputs included: an output of a channel not open is not
    // driven, and its level is not known (13.5).
    for (std::uint32_t index = 0; index < channel.points.size(); ++index) {
        const PointRef ref = channel.points[index];
        if (!ref.served) {
            continue;  // of a disabled device: NOT_INIT stays (3.5)
        }
        if (status == OpenStatus::ABSENT) {
            ++channel.local.devices[ref.device].points_absent;
        }
        const CompiledPoint& point =
            channel.served.compiled->devices[ref.device].points[ref.point];
        process_sample(point.rules, channel.states[index], failed,
                       NO_COMPANIONS, times, processed_);
        write(channel, index);
    }
    tags.delivery_ends();
}

SCADA_RT HalChannelState& ScanEngine::scan_state(Channel& channel) noexcept {
    if (channel.on_helper || channel.state == nullptr) {
        panic("the scan thread reached a state it does not own (D-359)");
    }
    return *channel.state;
}

SCADA_RT bool ScanEngine::scan_channel(Channel& channel) noexcept {
    if (channel.state == nullptr) {
        return false;  // not open: no HAL call (13.5); adopt() wrote its tags
    }
    SampleSink sink(
        std::span<DeliveredSample>(samples_).first(channel.points.size()));
    const std::int64_t before = clock_->monotonic_ns();
    const HalStatus status = cycle_status(
        hal_->read_inputs(*channel.served.compiled, scan_state(channel), sink));
    const SampleTimes times{.receive_time_ns = clock_->realtime_ns(),
                            .receive_mono_ns = clock_->monotonic_ns()};
    return apply_read(channel, status, sink.samples(), sink.dropped(), times,
                      times.receive_mono_ns - before, channel.reads.size());
}

SCADA_RT bool ScanEngine::apply_read(Channel& channel, HalStatus status,
                                     std::span<const DeliveredSample> samples,
                                     std::uint64_t dropped,
                                     const SampleTimes& times,
                                     std::int64_t duration_ns,
                                     std::size_t reads) noexcept {
    channel.counters->reads.fetch_add(1, std::memory_order_relaxed);
    if (ends_gone(channel, status)) {
        // Every READ_NOW held, a helper's taken after its post included:
        // none can reach the device now (D-406).
        return end_gone(channel, channel.reads.size());
    }
    // An OK read after a failed call is the device's return (D-253, "for
    // c2"): a PENDING row is sent at once. A failed one makes it unusable
    // for the fail-safe writes.
    if (status == HalStatus::OK && !channel.hal_ok) {
        for (const std::uint32_t row : channel.rows) {
            table_->device_returned(row);
        }
    }
    channel.hal_ok = status == HalStatus::OK;
    note_read(channel, status, duration_ns, times);
    note_call(channel, duration_ns);
    ++channel.scans;
    TagSink& tags = *channel.served.tags;
    tags.delivery_begins();
    if (status == HalStatus::OK) {
        deliver(channel, samples, times);
        if (dropped > 0) {
            channel.counters->stray_samples.fetch_add(
                dropped, std::memory_order_relaxed);
        }
        const std::uint64_t missing = fail_inputs(channel, times, true);
        if (missing > 0) {
            channel.counters->missing_samples.fetch_add(
                missing, std::memory_order_relaxed);
        }
    } else {
        // FAILED; ABSENT, which 13.5 allows from open_channel only; or GONE
        // of a channel with no slot, which has no main thread to give its
        // state to (ends_gone): the safe reading of each is that no input
        // was read (D-252).
        channel.counters->read_failures.fetch_add(1, std::memory_order_relaxed);
        (void)fail_inputs(channel, times, false);
    }
    tags.delivery_ends();
    check_staleness(channel, times.receive_mono_ns);
    // After the tags: a requester that sees the OK reads the new value.
    return reads > 0 && answer_reads(channel,
                                     status == HalStatus::OK
                                         ? samples
                                         : std::span<const DeliveredSample>(),
                                     reads);
}

SCADA_RT bool ScanEngine::ends_gone(const Channel& channel,
                                    HalStatus status) noexcept {
    // A test channel built with its state and no slot has no main thread
    // to give it back to: its GONE stays a FAILED call. On a helper channel
    // the helper let the state go before its answer (D-406), so the scan,
    // which took that answer, gives it back.
    return status == HalStatus::GONE && channel.state != nullptr &&
           channel.served.slot != nullptr;
}

SCADA_RT bool ScanEngine::end_gone(Channel& channel,
                                   std::size_t reads) noexcept {
    channel.counters->gone.fetch_add(1, std::memory_order_relaxed);
    // No HAL call from now on: the state is the main thread's once given
    // back (13.5).
    channel.state = nullptr;
    channel.hal_ok = false;
    channel.demoted = false;
    channel.ok_streak = 0;
    channel.gone = true;
    channel.local.link = ChannelLink::DISCONNECTED;
    // Worse: the atomic before the tag (set_device_state), and a new epoch,
    // so that an order checked before is refused at its execution (D-344).
    publish_devices(channel, DeviceStatus::CONNECTING);
    // 5.2's ABSENT, without COMM_FAIL, counted in `points_absent`, as for
    // an ABSENT open; the retries' ABSENT shows the same (adopt).
    fail_unopened(channel, OpenStatus::ABSENT);
    channel.shown_open = OpenStatus::ABSENT;
    // The committee's rule 1 on #525 (D-351): the level an applied
    // fail-safe write set is no longer known; the row is PENDING again and
    // is sent at once when the channel is open again.
    const std::int64_t now = clock_->monotonic_ns();
    for (const std::uint32_t row : channel.rows) {
        table_->level_unknown(row, now);
    }
    // Nor is any other level written (13.5): a reopen after a generation
    // change holds the line instead (`last_written`, D-355).
    for (std::optional<RawValue>& level : channel.written) {
        level.reset();
    }
    // In this cycle, whichever call ended it: `<output>.failsafe` shows 2.
    publish_fail_safe_states(channel);
    // give_back is this thread's last use of the state: after it the main
    // thread may close it, so nothing below (and no later edit) may touch
    // `channel.served.slot`'s state or call the HAL for this channel.
    channel.served.slot->give_back();
    // A READ_NOW taken in this cycle: no read reached the device, so it is
    // answered TIMEOUT NO_RESPONSE, as after a failed read (8.14).
    return reads > 0 &&
           answer_reads(channel, std::span<const DeliveredSample>(), reads);
}

SCADA_RT void ScanEngine::note_read(Channel& channel, HalStatus status,
                                    std::int64_t duration_ns,
                                    const SampleTimes& times) noexcept {
    const bool answered = status == HalStatus::OK;
    channel.local.requests.add(times.receive_mono_ns);
    channel.local.periods.add(times.receive_mono_ns);
    for (LocalDevice& device : channel.local.devices) {
        if (device.requests_per_scan == 0) {
            continue;  // no input of it is read: disabled, or outputs only
        }
        ++device.counts.requests;
        if (answered) {
            device.counts.last_ok_time_ns = times.receive_time_ns;
            device.response.add(duration_ns);
        } else {
            ++device.counts.errors;
            device.counts.last_status = static_cast<std::int64_t>(status);
        }
    }
    // The state (3.5, 0.36; D-344): DEMOTED at a failed call, RUNNING again
    // after RECOVERY_CYCLES OK reads in a row; at most one change a cycle,
    // since a failed write_outputs of this cycle has emptied the count.
    if (!answered) {
        demote(channel);
        return;
    }
    if (!channel.demoted) {
        return;
    }
    ++channel.ok_streak;
    if (channel.ok_streak < RECOVERY_CYCLES) {
        return;
    }
    channel.demoted = false;
    channel.ok_streak = 0;
    publish_devices(channel, DeviceStatus::RUNNING);
}

SCADA_RT void ScanEngine::demote(Channel& channel) noexcept {
    channel.ok_streak = 0;
    if (channel.demoted) {
        return;
    }
    channel.demoted = true;
    publish_devices(channel, DeviceStatus::DEMOTED);
}

SCADA_RT void ScanEngine::keep_written(Channel& channel, const HalWrite& write,
                                       HalWriteResult result) noexcept {
    if (result == HalWriteResult::OK) {
        channel.written[write.point] = write.value;
    } else if (result == HalWriteResult::UNKNOWN) {
        channel.written[write.point].reset();
    }
}

SCADA_RT void ScanEngine::count_writes(Channel& channel, HalStatus status,
                                       std::span<const HalWrite> writes,
                                       std::span<const HalWriteResult> results,
                                       std::int64_t sent_ns) noexcept {
    LocalChannel& local = channel.local;
    local.requests.add(sent_ns);
    // A new number marks the devices this call has counted already: one
    // request, and at most one error, per device and call.
    ++local.write_calls;
    for (std::size_t index = 0; index < writes.size(); ++index) {
        keep_written(channel, writes[index], results[index]);
        LocalDevice& device =
            local.devices[channel.points[writes[index].point].device];
        if (device.counted_call != local.write_calls) {
            device.counted_call = local.write_calls;
            device.call_failed = false;
            ++device.counts.requests;
        }
        if (results[index] != HalWriteResult::OK && !device.call_failed) {
            device.call_failed = true;
            ++device.counts.errors;
            if (status != HalStatus::OK) {
                device.counts.last_status = static_cast<std::int64_t>(status);
            }
        }
    }
}

SCADA_RT void ScanEngine::deliver(Channel& channel,
                                  std::span<const DeliveredSample> samples,
                                  const SampleTimes& times) noexcept {
    for (const DeliveredSample& sample : samples) {
        if (sample.point >= channel.points.size() ||
            !channel.points[sample.point].input) {
            channel.counters->stray_samples.fetch_add(
                1, std::memory_order_relaxed);
            continue;
        }
        const PointRef ref = channel.points[sample.point];
        const CompiledPoint& point =
            channel.served.compiled->devices[ref.device].points[ref.point];
        DeviceCounts& counted = channel.local.devices[ref.device].counts;
        if (sample.sample.outcome == driver::Outcome::NO_VALUE) {
            ++counted.sentinels;
        } else if (sample.sample.outcome == driver::Outcome::DEVICE_INVALID) {
            ++counted.invalid;
        }
        process_sample(point.rules, channel.states[sample.point], sample.sample,
                       NO_COMPANIONS, times, processed_);
        if (processed_.counts.kind_mismatch) {
            // A protocol fault, refused BAD: counted in `invalid` (11.1),
            // and the device's first one kept for the main thread's record
            // (D-376).
            ++counted.invalid;
            std::atomic<std::uint64_t>& first =
                channel.health[ref.device].first_kind;
            if (first.load(std::memory_order_relaxed) == 0) {
                first.store(
                    ((std::uint64_t{ref.point} + 1) << KIND_BITS) |
                        static_cast<std::uint8_t>(sample.sample.raw.kind),
                    std::memory_order_relaxed);
            }
        }
        channel.delivered_in[sample.point] = channel.scans;
        write(channel, sample.point);
    }
}

SCADA_RT std::uint64_t ScanEngine::fail_inputs(Channel& channel,
                                               const SampleTimes& times,
                                               bool only_missing) noexcept {
    const RawSample failed{.outcome = driver::Outcome::COMM_FAIL};
    std::uint64_t written = 0;
    for (std::uint32_t index = 0; index < channel.points.size(); ++index) {
        const PointRef ref = channel.points[index];
        if (!ref.input ||
            (only_missing && channel.delivered_in[index] == channel.scans)) {
            continue;
        }
        const CompiledPoint& point =
            channel.served.compiled->devices[ref.device].points[ref.point];
        process_sample(point.rules, channel.states[index], failed,
                       NO_COMPANIONS, times, processed_);
        write(channel, index);
        ++written;
    }
    return written;
}

SCADA_RT void ScanEngine::check_staleness(Channel& channel,
                                          std::int64_t now_mono_ns) noexcept {
    for (std::uint32_t index = 0; index < channel.points.size(); ++index) {
        const PointRef ref = channel.points[index];
        if (!ref.input) {
            continue;
        }
        const CompiledPoint& point =
            channel.served.compiled->devices[ref.device].points[ref.point];
        if (check_stale(point.rules, channel.states[index], now_mono_ns,
                        processed_)) {
            write(channel, index);
        }
    }
}

SCADA_RT void ScanEngine::write(Channel& channel,
                                std::uint32_t index) noexcept {
    const PointRef ref = channel.points[index];
    channel.served.tags->write_point(ref.device, ref.point, processed_);
}

}  // namespace scada::driver::detail
