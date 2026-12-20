// scada-drv-scan-test: a driver process of local I/O on the test HAL, for
// the integration tests of the scan runner (#107 slice 107-c1b1, D-305).
// `main` only runs scan_test_run (drv_scan_test_support.cpp).

#include "drv_scan_test_support.h"

int main(int argc, char** argv) {
    return scada::driver::test::scan_test_run(argc, argv);
}
