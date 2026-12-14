#ifndef SCADA_MODBUS_SIM_OPTIONS_H
#define SCADA_MODBUS_SIM_OPTIONS_H

// The command line of `scada-modbus-sim` (decision D-243), and its map file.
//
//   scada-modbus-sim [--listen NAME[:[ADDRESS:]PORT]]...
//                    [--listen-rtu NAME[:[ADDRESS:]PORT]]...
//                    [--pty NAME]... [--control PATH] [--map FILE]
//   scada-modbus-sim --help

#include "scada/common/status.h"
#include "scada/modbus_sim/server.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::modbus_sim {

struct Options {
    ServerOptions server;
    std::string map_file;  // empty: none
    bool help = false;
};

// The options of `arguments` (argv without argv[0]); nothing, with the
// reason in `why`, when they are not valid: no listener, a name given
// twice, a port outside 0 to 65,535, an address that is not dotted IPv4, an
// unknown option.
[[nodiscard]] std::optional<Options> parse_options(
    std::span<const std::string_view> arguments, std::string& why);

// The usage text of `--help`.
[[nodiscard]] std::string usage();

// The largest map file read (300 devices with their values fit easily).
inline constexpr std::size_t MAX_MAP_BYTES = std::size_t{16} << 20U;

// Applies every line of the map file at `path` to `server`, in order; empty
// lines and lines starting with `#` are skipped. Stops at the first line
// that is not carried out, with `why` naming the file, line and reason.
[[nodiscard]] Status apply_map(Server& server, const std::string& path,
                               std::string& why);

// The executable's whole life: parses `arguments`, opens the server, applies
// the map, and serves until SIGTERM, SIGINT or SIGHUP. Report lines go to
// standard output unbuffered, errors to standard error. Returns 0 after a
// stop signal, 1 when the server cannot run, 2 for a usage error.
[[nodiscard]] int run(std::span<const std::string_view> arguments);

}  // namespace scada::modbus_sim

#endif  // SCADA_MODBUS_SIM_OPTIONS_H
