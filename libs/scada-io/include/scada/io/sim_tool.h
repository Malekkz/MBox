#ifndef SCADA_IO_SIM_TOOL_H
#define SCADA_IO_SIM_TOOL_H

// The control tool `scada-io-sim` of the `scada-io` simulator (driver
// interface contract 14, "the control tool"; #107, D-307). The executable
// only hands its arguments here.
//
//   scada-io-sim --state PATH create [--ring SLOTS] NAME=KEY[,KEY]...
//   scada-io-sim --state PATH COMMAND [WORD]...
//   scada-io-sim --help
//
// `create` makes the state file for the channels given, each with its line
// keys, and a ring of SLOTS writes per channel (default 1024). COMMAND and
// its words are one command of `sim_command.h`; `report` and `levels` map
// the state read-only and print, every other command writes its setting.

#include <cstdint>
#include <ostream>
#include <span>
#include <string_view>

namespace scada::io::sim {

// The exit statuses of the tool.
inline constexpr int TOOL_OK = 0;
// The state could not be made or opened, or names no such channel or line.
inline constexpr int TOOL_FAILED = 1;
// The arguments are not a command.
inline constexpr int TOOL_USAGE = 2;

// The ring size `create` gives without `--ring`.
inline constexpr std::uint32_t DEFAULT_RING_SLOTS = 1024;

// Runs the tool with `args` (without the program's name): the output of
// `report`, `levels` and `--help` goes to `out`, a reason for a failure to
// `err`, one line starting `scada-io-sim: `. Returns one of TOOL_*.
//
// `report` prints one line per write attempt, in order:
//   N write|safe KEY 0|1 applied|refused scada-io|scada-io-safe TIME_NS
//   N incomplete      a slot that does not read as one a writer published
// then `dropped COUNT`, the attempts a full ring did not keep. `levels`
// prints `KEY 0|1|unset` per line.
[[nodiscard]] int run_tool(std::span<const std::string_view> args,
                           std::ostream& out, std::ostream& err);

}  // namespace scada::io::sim

#endif  // SCADA_IO_SIM_TOOL_H
