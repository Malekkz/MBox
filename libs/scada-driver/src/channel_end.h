#ifndef SCADA_DRIVER_SRC_CHANNEL_END_H
#define SCADA_DRIVER_SRC_CHANNEL_END_H

// Which local outputs end when their channels end while the process goes on
// (a reload or a generation change; driver interface contract 8.13.1, 13.5;
// #107, #528, D-355). Review by a person: fail-safe output behaviour. Main
// thread; may allocate.

#include "scada/driver/compiled.h"
#include "scada/driver/reload.h"

#include <vector>

namespace scada::driver::detail {

struct ChannelEnd {
    // Every output writes its `on_shutdown` (a reload through the detach),
    // else only those in `gone`. A flag of its own, so that an empty list
    // ends no output rather than all.
    bool every = false;
    // The outputs the new configuration no longer serves. One of them with
    // `on_shutdown: hold` is left at its level with no writer, which is
    // journalled and logged (the committee on #528, Q3).
    std::vector<OutputAt> gone;
};

// Every output `config` serves: none of a disabled device or channel
// (D-334), whose lines are not in the open.
[[nodiscard]] std::vector<OutputAt> served_outputs(
    const CompiledConfig& config);

// The outputs `old` serves and `now` does not: removed, or disabled with
// their device or channel, or perhaps on another line under the same name,
// whose old line then has no writer (F1 of the SCADA ruling; D-355).
[[nodiscard]] std::vector<OutputAt> gone_outputs(const CompiledConfig& old,
                                                 const CompiledConfig& now);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_CHANNEL_END_H
