// The write budget of fail-safe writes (#287 slice 287-c2, D-272). Review
// by a person: fail-safe output behaviour and command handling.

#include "fail_safe_budget.h"

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver::detail {

namespace {

bool limited(const WriteLimits& limits) noexcept {
    return limits.min_interval_ns > 0 || limits.max_per_day > 0;
}

// Whether output `out` of `unit` has a slot.
bool has_slot(const CompiledDevice& unit, const CompiledOutput& out) noexcept {
    return out.point < unit.points.size() &&
           (out.fail_safe.safe || out.fail_safe.release) &&
           limited(unit.points[out.point].write_limits);
}

std::size_t slot_count(std::span<const CompiledChannel> channels) noexcept {
    std::size_t count = 0;
    for (const CompiledChannel& channel : channels) {
        for (const CompiledDevice& unit : channel.devices) {
            for (const CompiledOutput& out : unit.outputs) {
                count += has_slot(unit, out) ? 1U : 0U;
            }
        }
    }
    return count;
}

}  // namespace

FailSafeBudgets::FailSafeBudgets(std::span<const CompiledChannel> channels)
    : channels_(channels),
      slots_(slot_count(channels)),
      // Two uses per slot at most are not yet taken (see the header).
      uses_(2 * slot_count(channels)) {
    std::size_t count = 0;
    first_.resize(channels.size());
    for (std::uint32_t channel = 0; channel < channels.size(); ++channel) {
        const CompiledChannel& each = channels[channel];
        for (std::uint32_t device = 0; device < each.devices.size(); ++device) {
            const CompiledDevice& unit = each.devices[device];
            first_[channel].push_back(
                static_cast<std::uint32_t>(outputs_.size()));
            for (std::uint32_t output = 0; output < unit.outputs.size();
                 ++output) {
                const CompiledOutput& out = unit.outputs[output];
                if (!has_slot(unit, out)) {
                    outputs_.push_back(NO_BUDGET);
                    continue;
                }
                outputs_.push_back(static_cast<std::uint32_t>(count++));
                places_.push_back(Place{.channel = channel,
                                        .device = device,
                                        .output = output,
                                        .point = out.point});
            }
        }
    }
}

std::uint32_t FailSafeBudgets::slot_of(std::uint32_t channel,
                                       std::uint32_t device,
                                       std::uint32_t output) const noexcept {
    if (channel >= first_.size() || device >= first_[channel].size()) {
        return NO_BUDGET;
    }
    const std::size_t index =
        static_cast<std::size_t>(first_[channel][device]) + output;
    if (output >= channels_[channel].devices[device].outputs.size() ||
        index >= outputs_.size()) {
        return NO_BUDGET;
    }
    return outputs_[index];
}

bool FailSafeBudgets::move(std::uint32_t slot, BudgetSlot from,
                           BudgetSlot next) noexcept {
    auto expected = static_cast<std::uint8_t>(from);
    return slots_[slot].state.compare_exchange_strong(
        expected, static_cast<std::uint8_t>(next), std::memory_order_acq_rel,
        std::memory_order_acquire);
}

BudgetTake FailSafeBudgets::take(std::uint32_t slot, std::int64_t& expiry_ns,
                                 bool& asked) noexcept {
    asked = false;
    switch (state(slot)) {
        case BudgetSlot::GRANTED:
            // GRANTED is the scan thread's to leave: the command thread
            // moves only WANTED.
            expiry_ns = slots_[slot].expiry_ns.load(std::memory_order_relaxed);
            move(slot, BudgetSlot::GRANTED, BudgetSlot::EMPTY);
            return BudgetTake::SEND;
        case BudgetSlot::SPENT:
            return BudgetTake::SPENT;
        case BudgetSlot::EMPTY:
            asked = move(slot, BudgetSlot::EMPTY, BudgetSlot::WANTED);
            return BudgetTake::WAIT;
        case BudgetSlot::WANTED:
            break;
    }
    return BudgetTake::WAIT;
}

void FailSafeBudgets::used(std::uint32_t slot, bool sent, std::int64_t sent_ns,
                           std::int64_t expiry_ns) noexcept {
    // The ring has room (see the header); a full one would be a broken
    // rule, and the use is then lost rather than waited for.
    (void)uses_.push(BudgetUse{.slot = slot,
                               .sent = sent,
                               .sent_ns = sent_ns,
                               .expiry_ns = expiry_ns});
}

void FailSafeBudgets::give_back(std::uint32_t slot) noexcept {
    switch (state(slot)) {
        case BudgetSlot::GRANTED: {
            const std::int64_t expiry =
                slots_[slot].expiry_ns.load(std::memory_order_relaxed);
            move(slot, BudgetSlot::GRANTED, BudgetSlot::EMPTY);
            used(slot, false, 0, expiry);
            return;
        }
        case BudgetSlot::WANTED:
            // The command thread may grant it meanwhile: then it is
            // GRANTED, and the next give_back returns it.
            move(slot, BudgetSlot::WANTED, BudgetSlot::EMPTY);
            return;
        case BudgetSlot::SPENT:
            move(slot, BudgetSlot::SPENT, BudgetSlot::EMPTY);
            return;
        case BudgetSlot::EMPTY:
            return;
    }
}

bool FailSafeBudgets::take_use(BudgetUse& out) noexcept {
    return uses_.pop(out);
}

bool FailSafeBudgets::grant(std::uint32_t slot,
                            std::int64_t expiry_ns) noexcept {
    // The expiry first, released with GRANTED.
    slots_[slot].expiry_ns.store(expiry_ns, std::memory_order_relaxed);
    return move(slot, BudgetSlot::WANTED, BudgetSlot::GRANTED);
}

bool FailSafeBudgets::spend(std::uint32_t slot) noexcept {
    return move(slot, BudgetSlot::WANTED, BudgetSlot::SPENT);
}

void FailSafeBudgets::carry_grant(std::uint32_t slot,
                                  std::int64_t expiry_ns) noexcept {
    slots_[slot].expiry_ns.store(expiry_ns, std::memory_order_relaxed);
    slots_[slot].state.store(static_cast<std::uint8_t>(BudgetSlot::GRANTED),
                             std::memory_order_release);
}

}  // namespace scada::driver::detail
