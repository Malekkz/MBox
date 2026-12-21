#ifndef SCADA_IO_PROCESS_H
#define SCADA_IO_PROCESS_H

// What the executable scada-io wires together (#107, D-305, D-312): its
// process name, its command line, the memory lock, the I/O HAL and the
// framework's Driver. The executable's `main` only hands it the command
// line; the logic is here, so that it is unit-tested.

#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>

namespace scada::io {

// The process of this executable in the configuration (CS 12.2, 13.3).
inline constexpr std::string_view PROCESS = "io";

// The command line of the store mode, the way the unit will run it. No
// option sets the scan period: it is DI 13.1's default until the
// configuration carries one (D-312).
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

// The process `io`: the options, the logger, the memory lock (D-312), then
// the I/O HAL and the framework's Driver over it in store mode, run until
// it ends; the exit status. Blocks the stop signals before any thread
// starts. The HAL is destroyed before the Driver detaches (D-305, steps 6
// and 7). Ends the process with std::_Exit when a thread cannot be joined
// (coding standard 7). `before_run`, if given, is called right before the
// Driver runs: a test build's hook.
[[nodiscard]] int run_process(std::span<const char* const> argv,
                              void (*before_run)() = nullptr);

}  // namespace scada::io

#endif  // SCADA_IO_PROCESS_H
