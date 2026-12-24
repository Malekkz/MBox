// scada-drv-test-counted: scada-drv-test with a counting operator new
// (decision D-240, #294). From right before the driver runs until it
// returns, every allocation of LARGE_BLOCK_BYTES or more through operator
// new is counted; at the end it prints
// "scada-drv-test-counted: large allocations <n>, largest <bytes>" to
// stderr. The large containers of load, compile, engine build and a
// generation change take their blocks from LargeAllocator, which maps them
// and never calls operator new for them: the count is 0 unless one of them
// went back to the heap. The code cannot call malloc, calloc or realloc
// itself (the banned-function check), so operator new sees every block it
// asks for; a linker wrap of malloc, as scada-driver-alloc-test has
// (D-236), would see nothing more. Test code; not in the sanitizer builds,
// whose runtime replaces operator new itself. Each SIGUSR2 is answered
// with the malloc heap's figures and VmSize (HeapProbe, #400, D-261; #485,
// D-282), for the generation-change memory gates.

#include "counting_allocator.h"
#include "drv_test_support.h"
#include "heap_probe.h"

#include <cstdio>

int main(int argc, char** argv) {
    namespace test = scada::driver::test;
    int status = 0;
    {
        // Before the driver's threads, which inherit SIGUSR2 blocked.
        const test::HeapProbe probe;
        status = test::drv_test_run(argc, argv, &test::start_counting);
    }
    test::stop_counting();
    static_cast<void>(std::fputs(
        test::counted_line("scada-drv-test-counted").c_str(), stderr));
    return status;
}
