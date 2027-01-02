// scada-drv-test: a driver process of the test protocol, for the
// integration tests of the driver process (decision D-142). `main` only
// runs drv_test_run (drv_test_run.cpp).

#include "drv_test_support.h"
#include "scada/common/core_dump.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/check.h"
#include "scada/driver/driver.h"

#include <cerrno>
#include <cstddef>
#include <iostream>
#include <span>
#include <system_error>

int main(int argc, char** argv) {
    // First, as a service's main() does, and not in the check mode (#545,
    // D-360).
    if (!scada::driver::argv_asks_for_check(std::span<const char* const>(
            argv, static_cast<std::size_t>(argc)))) {
        (void)scada::use_normal_scheduler();
    } else if (!scada::forbid_core_dump().ok()) {
        // As a driver's check mode, first (D-418).
        const int error = errno;
        std::cerr << "the check could not be made non-dumpable: "
                  << std::generic_category().message(error) << '\n';
        return scada::driver::EXIT_ERROR;
    }
    return scada::driver::test::drv_test_run(argc, argv, nullptr);
}
