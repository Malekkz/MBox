// scada-io: the local I/O process (`io`; #107, D-305). The logic is in
// libscada-io (`run_process`) and libscada-driver; main only hands it the
// command line.

#include "scada/common/thread_policy.h"
#include "scada/driver/check.h"
#include "scada/io/process.h"

#include <cstddef>
#include <span>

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
    }
    return scada::io::run_process(arguments);
}
