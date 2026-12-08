// scada-drv-modbus-counted: scada-drv-modbus with a counting operator new
// (decisions D-240, D-257). From right before the driver runs until it
// returns, every allocation of LARGE_BLOCK_BYTES or more through operator
// new is counted; at the end it prints
// "scada-drv-modbus-counted: large allocations <n>, largest <bytes>" to
// stderr, which the memory gate reads. Test code; not in the sanitizer
// builds.

#include "counting_allocator.h"
#include "scada/drv_modbus/process.h"

#include <cstddef>
#include <cstdio>
#include <span>

int main(int argc, char** argv) {
    namespace test = scada::driver::test;
    const int status = scada::drv_modbus::run_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
        &test::start_counting);
    test::stop_counting();
    static_cast<void>(std::fputs(
        test::counted_line("scada-drv-modbus-counted").c_str(), stderr));
    return status;
}
