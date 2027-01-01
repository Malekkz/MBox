#ifndef SCADA_IO_PROCESS_H
#define SCADA_IO_PROCESS_H

// What the executable scada-io wires together (#107, D-305, D-312): its
// process name, its command line, the memory lock, the I/O HAL and the
// framework's Driver. The executable's `main` only hands it the command
// line; the logic is here, so that it is unit-tested.

#include "scada/common/log.h"
#include "scada/driver/driver.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io {

// The process of this executable in the configuration (CS 12.2, 13.3).
inline constexpr std::string_view PROCESS = "io";

// True for the process this executable serves: the predicate of the check
// mode (CS 13.1; D-358).
[[nodiscard]] bool io_process(std::string_view process) noexcept;

// The unit's runtime directory.
inline constexpr std::string_view DEFAULT_RUNTIME_DIR = "/run/scada-io";

// Whose command line it is: they take the same options.
enum class Program : std::uint8_t { IO = 1, SAFE };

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
    // `--runtime-dir DIR`: where the configuration served is recorded for
    // the stop step (DI 13.4, D-354); DEFAULT_RUNTIME_DIR without it.
    std::string runtime_dir;
    bool help = false;  // `--help`: print the usage, exit 0
};

// The options of `argv` (the program's name first), or nothing with the
// reason and the usage written to `err`. Never throws for any input.
[[nodiscard]] std::optional<ProcessOptions> parse_options(
    std::span<const char* const> argv, std::ostream& err,
    Program program = Program::IO);

// The usage text, for `--help` and for a malformed command line.
[[nodiscard]] std::string_view usage(Program program = Program::IO) noexcept;

// The kernel setting that lets compaction move locked pages (D-357).
inline constexpr std::string_view COMPACT_UNEVICTABLE_ALLOWED =
    "/proc/sys/vm/compact_unevictable_allowed";

// Once at the start, after the memory lock is held (D-312), never in the
// scan: reads the file at `path` once, read only, and logs one WARNING
// `io-locked-pages-movable` if it holds exactly "1", with or without a
// newline (DI 11.3; D-357). Anything else, a missing or unreadable file
// included, logs nothing. Never stops the start. May throw std::bad_alloc.
void warn_if_locked_pages_movable(Logger& logger, const std::string& path);

// What a test build changes of a run. The product's `main` passes none.
struct TestHooks {
    // Called right before the Driver runs.
    void (*before_run)() = nullptr;
    // The scan period in ns, in place of the file's `scan_period` at every
    // start and reload (D-317); 0 keeps the file's. Set only
    // by the test executable `scada-io-counted`, compiled in, so that
    // conformance test 3's 10,000 cycles take seconds (D-305); never a
    // command-line option and never installed.
    std::int64_t scan_period_ns = 0;
    // Re-times of the scan, each asked for once its progress is reached
    // (DriverSettings::scan_retimes, D-323); empty: none. Set only by
    // `scada-io-counted`, so that conformance test 3 counts across them.
    std::vector<driver::ScanRetime> scan_retimes;
    // The tag library's clock check interval in ns, above 0: due at every
    // attach and then at that interval (DriverSettings::
    // clock_check_interval_ns, D-331); 0: once a minute. Set only by
    // `scada-io-counted`, to keep the check due through the counted cycles.
    std::int64_t clock_check_interval_ns = 0;
    // Called on the loader thread after and before each load
    // (DriverSettings::load_hold and load_open_hold); empty: none. Set only
    // by the test executable `scada-io-held` (D-355).
    std::function<void()> load_hold;
    std::function<void()> load_open_hold;
    // Asked on the command thread before it takes requests
    // (DriverSettings::take_gate); empty: none. Set only by the same.
    std::function<bool()> take_gate;
    // Asked where a local reload in place may be held
    // (DriverSettings::local_reload_hold); empty: never. Set only by the
    // same, so that a test reads the process's descriptors while it is held
    // (#107 107-e2b).
    std::function<bool(driver::DriverSettings::LocalHold)> local_reload_hold;
};

// The process `io`. `--check` first, before anything else (no signals, no
// logger, no memory lock): the check mode of CS 13.1 over the I/O HAL's
// compile, with its own exit status (D-358). Otherwise the options, the
// logger, the memory lock (D-312), then
// the I/O HAL and the framework's Driver over it in store mode, run until
// it ends; the exit status. Blocks the stop signals before any thread
// starts. The HAL is destroyed before the Driver detaches (D-305, steps 6
// and 7). Ends the process with std::_Exit when a thread cannot be joined
// (coding standard 7). Memory that runs out before the run ends it with
// EXIT_ERROR; no exception leaves. `hooks` are a test build's.
[[nodiscard]] int run_process(std::span<const char* const> argv,
                              const TestHooks& hooks = {}) noexcept;

// `scada-io-safe`, the stop step of `scada-io` (DI 13.4; D-354): the
// options, the logger, the I/O HAL and libscada-driver's stop step; the exit
// status. `scheduler_refusal` is what `use_normal_scheduler` returned to
// main, which calls it first (D-349): not 0 is logged as a WARNING, and the
// step runs under the policy it has. Neither locks memory nor attaches as a
// process. No exception leaves.
[[nodiscard]] int run_safe_process(std::span<const char* const> argv,
                                   int scheduler_refusal) noexcept;

}  // namespace scada::io

#endif  // SCADA_IO_PROCESS_H
