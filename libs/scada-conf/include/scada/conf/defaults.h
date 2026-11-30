#ifndef SCADA_CONF_DEFAULTS_H
#define SCADA_CONF_DEFAULTS_H

// The defaults of the configuration schemas contract, in one place, for
// every reader of a key that the tree may leave out: validation, the tag
// set and the expanded file each take a default from here and keep no
// table of their own. A default written as text is the text the expanded
// file stores for it (13.3).

#include <cstdint>
#include <string_view>

namespace scada::conf::defaults {

// `areas.yaml` (section 7.1).

// `authority.local_blocks_auto`: whether local also blocks automatic
// commands.
inline constexpr std::string_view LOCAL_BLOCKS_AUTO = "false";

// `system.yaml` (section 3).

// `data_plane.generation_change_limit`: the time limit of a coordinated
// restart (reference 5.5).
inline constexpr std::string_view GENERATION_CHANGE_LIMIT = "5s";

// `data_plane.processes.<process>.control_attach_grace` (driver interface
// contract 8.13.2).
inline constexpr std::string_view CONTROL_ATTACH_GRACE = "60s";

// `realtime.io_priority`: the `SCHED_FIFO` priority of the `scada-io` scan
// thread, above every control task (section 9.1).
inline constexpr std::int64_t IO_PRIORITY = 95;
inline constexpr std::string_view IO_PRIORITY_TEXT = "95";

// `realtime.cpus` has no default: none means no CPU isolation.

}  // namespace scada::conf::defaults

#endif  // SCADA_CONF_DEFAULTS_H
