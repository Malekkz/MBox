#ifndef SCADA_DRV_MODBUS_PROCESS_H
#define SCADA_DRV_MODBUS_PROCESS_H

// What the executable scada-drv-modbus wires together (decision D-257): its
// process name, its command line and the transport of each channel. The
// executable's `main` only parses, wires and runs; the logic is here, so
// that it is unit-tested.

#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>

namespace scada::drv_modbus {

// The process of this driver in the configuration (CS 12.2): `scada-conf`
// names the executable by the process's protocol.
inline constexpr std::string_view PROCESS = "drv-modbus";

// True for the process this executable serves; the predicate of the check
// mode (CS 13.1).
[[nodiscard]] bool modbus_process(std::string_view process) noexcept;

// The command line of the store mode, the way the unit runs it.
struct ProcessOptions {
    // `--store DIR`: the version store (CS 13.2); required.
    std::string store_dir;
    // `--base-dir DIR`, `--retain-dir DIR`, `--tagd-uid N`: the tag
    // database's paths and scada-tagd's user, for tests; empty and -1 take
    // the defaults of `scada_tag_attach` (TD 4).
    std::string base_dir;
    std::string retain_dir;
    std::int64_t tagd_uid = -1;
    bool help = false;  // `--help`: print the usage, exit 0
};

// The options of `argv` (the program's name first), or nothing with the
// reason and the usage written to `err`. Never throws for any input.
[[nodiscard]] std::optional<ProcessOptions> parse_options(
    std::span<const char* const> argv, std::ostream& err);

// The usage text, for `--help` and for a malformed command line.
[[nodiscard]] std::string_view usage() noexcept;

// The transport of `channel`: for `tcp` and `rtu_over_tcp`, a TCP
// connection to its `host` and `port` (CS A.1), with the socket's user
// timeout of DI 7.3; the framing is the channel's transport kind. Null for
// a channel this build does not run (`rtu` until #106), which the framework
// never asks for since the compile disables it (D-244). The clock must
// outlive the transport.
[[nodiscard]] std::unique_ptr<driver::Transport> make_transport(
    const driver::CompiledChannel& channel, const driver::Clock& clock);

// The process `drv-modbus` (D-257): the check mode if `argv` asks for it
// (CS 13.1), else the options, the logger and the framework's Driver in
// store mode, run until it ends; the exit status. `before_run`, if given,
// is called right before the Driver runs: a test build's hook (D-240).
// Blocks the stop signals before any thread starts. Ends the process with
// std::_Exit when a thread cannot be joined (coding standard 7).
[[nodiscard]] int run_process(std::span<const char* const> argv,
                              void (*before_run)() = nullptr);

}  // namespace scada::drv_modbus

#endif  // SCADA_DRV_MODBUS_PROCESS_H
