#ifndef SCADA_DRIVER_CHECK_H
#define SCADA_DRIVER_CHECK_H

// The check mode of a driver executable (configuration schemas 13.1, driver
// interface contract 10; slice 8a-4, D-211; for a HAL, D-358): `scada-conf`
// runs `scada-drv-<protocol> --check`, or `scada-io --check`, as a child
// process at validation, with the
// expanded file on descriptor 3. The check loads it with the loader of the
// start, runs the compile of the start (`compile_file`: `configure`, `plan`
// and the framework's own checks) and writes its diagnostics to standard
// output in the line form of 13.1 (`conf::check_mode_lines`). It attaches to
// nothing, opens no port, socket or device, starts no thread and writes no
// file.

#include "scada/conf/expanded_config.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"

#include <span>
#include <string_view>

namespace scada::driver {

// The exit statuses of a check (13.1).
inline constexpr int CHECK_ACCEPTED = 0;
inline constexpr int CHECK_REFUSED = 1;
inline constexpr int CHECK_NOT_RUN = 2;

// The descriptors of a check: the expanded file and the two outputs.
struct CheckDescriptors {
    int input = 3;
    int output = 1;
    int error = 2;
};

// Runs the check mode and returns its exit status: CHECK_ACCEPTED with no
// error line; CHECK_REFUSED with at least one written (CF-641 to CF-699);
// CHECK_NOT_RUN when it could not run: `arguments` (the command line after
// the program's name) other than `--check` alone, an input descriptor that
// is no regular file open read-only, a file that does not load or is of a
// process `accepts` refuses (another protocol's), a refused compile without
// an error to write, memory, or an output that cannot be written. Why it
// could not run goes to the error descriptor, which `scada-conf` logs and
// never parses. `protocol` is this executable's; its `configure` and `plan`
// run on the calling thread. Never throws; starts no thread, so that it runs
// under `RLIMIT_NPROC` 1 (13.1); uses no logger.
[[nodiscard]] int run_check(std::span<const std::string_view> arguments,
                            const FrameProtocol& protocol,
                            conf::ProcessPredicate accepts,
                            const CheckDescriptors& descriptors = {}) noexcept;

// As above for a driver of local I/O (`scada-io`, D-358): the compile is the
// HAL's (`compile_file` with `hal`, the start's), and everything else is the
// same: the arguments, the loader, the range of codes and the statuses.
// Only `describe_channels` of `hal` is called, which opens no device (driver
// interface contract 13.5).
[[nodiscard]] int run_check(std::span<const std::string_view> arguments,
                            const Hal& hal, conf::ProcessPredicate accepts,
                            const CheckDescriptors& descriptors = {}) noexcept;

// True when `arguments` (after the program's name) ask for the check mode:
// its first is `--check`. The executable then calls `run_check` before
// anything else (no signals, no logger, no service manager).
[[nodiscard]] bool asks_for_check(
    std::span<const std::string_view> arguments) noexcept;

// The same for a `main()`'s `argv`, the program's name first: no
// allocation and no system call, so that `main()` can ask it before its
// first statement's `use_normal_scheduler()`, which the check mode skips
// (#545, D-360; conformance test 22's allowlist has no sched_setscheduler).
[[nodiscard]] bool argv_asks_for_check(
    std::span<const char* const> argv) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_CHECK_H
