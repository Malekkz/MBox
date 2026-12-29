#ifndef SCADA_IO_SRC_OPEN_LEVEL_H
#define SCADA_IO_SRC_OPEN_LEVEL_H

// The level an open requests an output line at, the same for every backend
// (driver interface contract 13.4, 13.5; D-355, D-351). Internal to
// libscada-io.

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"

#include <cstddef>
#include <optional>

namespace scada::io::detail {

// The output's level for an open of `kind` (D-355, D-351): its safe
// level where driver::opens_at_safe says so (START: `at_start: safe`;
// REOPEN: any safe value), the level given for LEVEL at START only (a
// reopen after a GONE replays nothing), or empty for hold, an output that
// is not one line of the channel, or one of a disabled device, to which
// nothing is sent (3.5). `index` is set to its point within the channel,
// whose device's first point is `first` and which has `points` points.
[[nodiscard]] std::optional<bool> level_at_start(
    const driver::CompiledDevice& device, const driver::CompiledOutput& output,
    driver::OpenKind kind, std::size_t first, std::size_t points,
    std::size_t& index) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_SRC_OPEN_LEVEL_H
