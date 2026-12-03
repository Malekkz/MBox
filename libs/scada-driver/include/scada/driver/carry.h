#ifndef SCADA_DRIVER_CARRY_H
#define SCADA_DRIVER_CARRY_H

// What the engine of a channel's new configuration takes from the engine of
// the configuration before, at a reload (DI 3.2, 12; decision D-216): the
// run-time objects matched by name, from the reload's plan (reload.h).

#include "scada/common/result.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/compiled.h"
#include "scada/driver/reload.h"

#include <cstddef>

namespace scada::driver {

// The carry of channel `plan.channels[index]` from `old` (the old
// configuration's channel of its name) to `now`. `plan` has no refusal.
// INVALID_ARGUMENT when the plan does not pair with the channels;
// RESOURCE_EXHAUSTED without memory.
[[nodiscard]] Result<ChannelCarry> channel_carry(
    const ReloadPlan& plan, std::size_t index, const CompiledChannel& old,
    const CompiledChannel& now) noexcept;

// The command thread's carry from `old` to `now` (D-217), every channel at
// once. `plan` has no refusal. INVALID_ARGUMENT when the plan does not
// pair with the configurations; RESOURCE_EXHAUSTED without memory.
[[nodiscard]] Result<CommandCarry> command_carry(
    const ReloadPlan& plan, const CompiledConfig& old,
    const CompiledConfig& now) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_CARRY_H
