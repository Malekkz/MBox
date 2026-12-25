// scada-io-safe: the stop step of scada-io (driver interface contract 13.4;
// #107, D-354). The logic is in libscada-driver's stop step; main only hands
// the command line to libscada-io.

#include "scada/common/thread_policy.h"
#include "scada/io/process.h"

#include <cstddef>
#include <span>

int main(int argc, char** argv) {
    // First: the step runs beside other processes, whatever policy it was
    // started under (D-349).
    const int scheduler_refusal = scada::use_normal_scheduler();
    return scada::io::run_safe_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
        scheduler_refusal);
}
