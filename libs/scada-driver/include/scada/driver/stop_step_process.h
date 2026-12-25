#ifndef SCADA_DRIVER_STOP_STEP_PROCESS_H
#define SCADA_DRIVER_STOP_STEP_PROCESS_H

// The stop step of local outputs as a process runs it (driver interface
// contract 13.4; #107, D-274, D-354): `scada-io-safe`, started by the
// service manager after every stop of `scada-io`, in the same unit and as
// the same user.

#include "scada/common/log.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"

#include <cstdint>
#include <string>

namespace scada::driver {

struct StopStepSettings {
    // The process whose outputs are written: `io`.
    std::string process;
    std::string store_dir;
    // Where that process recorded the configuration it served. The record
    // is trusted only when the caller's own user owns it.
    std::string running_dir;
    // As in DriverSettings.
    std::string base_dir;
    std::string retain_dir;
    std::int64_t tagd_uid = -1;
};

// Chooses the configuration, writes each output's on_shutdown and releases
// the lines, within 5 s; every step is logged. Returns the exit status:
// EXIT_ERROR when no configuration could be loaded or an output could not be
// written, else EXIT_OK, also when the process has no channel. Blocks; main
// thread.
[[nodiscard]] int run_stop_step_process(const Hal& hal,
                                        const StopStepSettings& settings,
                                        const Clock& clock,
                                        Logger& logger) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_STOP_STEP_PROCESS_H
