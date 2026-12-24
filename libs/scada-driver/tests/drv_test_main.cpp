// scada-drv-test: a driver process of the test protocol, for the
// integration tests of the driver process (decision D-142). `main` only
// runs drv_test_run (drv_test_run.cpp).

#include "drv_test_support.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/check.h"

#include <cstddef>
#include <span>

int main(int argc, char** argv) {
    // First, as a service's main() does, and not in the check mode (#545,
    // D-360).
    if (!scada::driver::argv_asks_for_check(std::span<const char* const>(
            argv, static_cast<std::size_t>(argc)))) {
        (void)scada::use_normal_scheduler();
    }
    return scada::driver::test::drv_test_run(argc, argv, nullptr);
}
