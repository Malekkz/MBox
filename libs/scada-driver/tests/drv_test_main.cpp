// scada-drv-test: a driver process of the test protocol, for the
// integration tests of the driver process (decision D-142). `main` only
// runs drv_test_run (drv_test_run.cpp).

#include "drv_test_support.h"

int main(int argc, char** argv) {
    return scada::driver::test::drv_test_run(argc, argv, nullptr);
}
