#ifndef SCADA_IO_SRC_SIMULATOR_H
#define SCADA_IO_SRC_SIMULATOR_H

// What the simulator backend keeps for one open channel, for the library's
// own tests: the level of an output line, which the backend never reads back
// into a sample (DI 14).

#include "scada/driver/hal.h"

#include <cstdint>
#include <optional>

namespace scada::io::detail {

// The level stored for the point at `point` (its index within the channel)
// of a simulator channel's state: the level on the wire, so an
// `active_low` line's is the inverse of what was ordered (#664); empty for
// any other state or a point past the last.
[[nodiscard]] std::optional<bool> simulator_level(
    const driver::HalChannelState& state, std::uint32_t point) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_SRC_SIMULATOR_H
