#ifndef SCADA_DRIVER_WRITE_LIST_WARNINGS_H
#define SCADA_DRIVER_WRITE_LIST_WARNINGS_H

// The framework's warning on a write list that holds its unit too long
// (driver interface contract 6.6, 17.1: CW-642; #136 C-10, D-385). A list
// of n writes is an exclusive sequence that keeps the write interval
// between its writes (D-136), so it holds its unit and the unit's siblings
// for (n - 1) write intervals with no poll or keep-alive. Given by the
// compile after the devices are planned, so by every frame protocol's
// check mode at stage 7 (CS 13.1). A warning only: nothing is refused and
// nothing sent changes.

#include "scada/conf/diagnostic.h"
#include "scada/driver/compiled.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::detail {

// What a unit's longest write list holds it for, and what it is compared
// with. Each limit is 0 when it does not apply.
struct UnitHold {
    std::size_t device = 0;  // where the longest list is
    std::size_t output = 0;
    std::uint8_t writes = 0;   // its writes, n
    std::int64_t held_ns = 0;  // (n - 1) times the write interval
    std::int64_t poll_ns = 0;  // the shortest period of a group it reads
    std::int64_t idle_ns = 0;  // the shortest `idle_timeout` of its devices
    std::int64_t keepalive_ns = 0;  // the shortest `keepalive` of its devices
};

// For each unit of `channel` whose enabled devices have an output with a
// list of writes, in the order of its first device: the output with the
// longest list (the first such in the file's order), what that list holds
// the unit for and the unit's limits, from its enabled devices. The write
// interval is the one the scheduler keeps between two writes of the unit
// (6.4): the largest of all its devices' `min_write_interval`, a disabled
// one included, and of the channel's. Allocates.
[[nodiscard]] std::vector<UnitHold> unit_holds(const CompiledChannel& channel);

// Adds to `out` CW-642 for each unit of `channel` whose hold exceeds the
// shortest of its limits, once, at the place of the output with the
// longest list: `places[device][output]`, its code and message set here.
// An output without a place is skipped. Nothing on a disabled channel.
// Allocates.
void warn_long_write_lists(
    const CompiledChannel& channel,
    std::span<const std::vector<std::optional<conf::Diagnostic>>> places,
    conf::Diagnostics& out);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_WRITE_LIST_WARNINGS_H
