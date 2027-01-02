// scada-drv-modbus: the Modbus driver process (`drv-modbus`, decision
// D-257). The logic is in libscada-drv-modbus (`run_process`) and
// libscada-driver; main only hands it the command line.

#include "scada/common/core_dump.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/check.h"
#include "scada/drv_modbus/process.h"

#include <cerrno>
#include <cstddef>
#include <iostream>
#include <span>
#include <system_error>

int main(int argc, char** argv) {
    // First, before any thread exists, so that none inherits the policy the
    // process was started with (#545, D-360); a refusal is recorded once the
    // logger exists. Not in the check mode: it inherits SCHED_OTHER from
    // scada-conf's validation, starts no service thread, and its allowlist
    // (conformance test 22) has no sched_setscheduler.
    const std::span<const char* const> arguments(
        argv, static_cast<std::size_t>(argc));
    if (!scada::driver::argv_asks_for_check(arguments)) {
        (void)scada::use_normal_scheduler();
    } else if (!scada::forbid_core_dump().ok()) {
        // First, before it reads anything: the check's CPU limit ends it with
        // SIGXCPU, which must start no core_pattern helper (D-418).
        const int error = errno;
        std::cerr << "the check could not be made non-dumpable: "
                  << std::generic_category().message(error) << '\n';
        return scada::driver::CHECK_NOT_RUN;
    }
    return scada::drv_modbus::run_process(arguments);
}
