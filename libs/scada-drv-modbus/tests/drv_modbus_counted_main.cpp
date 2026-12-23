// scada-drv-modbus-counted: scada-drv-modbus with a counting operator new
// (decisions D-240, D-257). From right before the driver runs until it
// returns, every allocation of LARGE_BLOCK_BYTES or more through operator
// new is counted; at the end it prints
// "scada-drv-modbus-counted: large allocations <n>, largest <bytes>" to
// stderr, which the memory gate reads. Each SIGUSR2 is answered with the
// malloc heap's figures and VmSize (HeapProbe, #485, D-282), for the
// deployed settle gate. Test code; not in the sanitizer builds.

#include "counting_allocator.h"
#include "heap_probe.h"
#include "scada/drv_modbus/process.h"

#include <cstddef>
#include <cstdio>
#include <span>

int main(int argc, char** argv) {
    namespace test = scada::driver::test;
    int status = 0;
    {
        // Before the driver's threads, which inherit SIGUSR2 blocked.
        const test::HeapProbe probe;
        status = scada::drv_modbus::run_process(
            std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
            &test::start_counting);
    }
    test::stop_counting();
    static_cast<void>(std::fputs(
        test::counted_line("scada-drv-modbus-counted").c_str(), stderr));
    return status;
}
