// The executable gtest_shares_check_test.cmake lists: three suites whose
// test cases are only ever listed, never run (#678).
#include <gtest/gtest.h>

TEST(Alpha, One) {
    SUCCEED();
}
TEST(Alpha, Two) {
    SUCCEED();
}
TEST(Beta, One) {
    SUCCEED();
}
TEST(Gamma, One) {
    SUCCEED();
}
