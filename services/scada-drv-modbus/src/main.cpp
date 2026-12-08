// scada-drv-modbus: the Modbus driver process (`drv-modbus`, decision
// D-257). The logic is in libscada-drv-modbus (`run_process`) and
// libscada-driver; main only hands it the command line.

#include "scada/drv_modbus/process.h"

#include <cstddef>
#include <span>

int main(int argc, char** argv) {
    return scada::drv_modbus::run_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
}
