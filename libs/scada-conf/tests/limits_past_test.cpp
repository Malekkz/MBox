// The point limit of an instance (CF-414, contract 1.3; decision D-114) at
// N + 1, apart from the test at N (`limits_test.cpp`), so that each has its
// own time limit (#190).

#include "expand_cases.h"
#include "point_limit_tree.h"

#include <gtest/gtest.h>

namespace scada::conf {
namespace {

// One point more than 65,536 is CF-414, on the points of the instance
// after step 4 (C2 of the review of #146).
TEST(Expand, OnePastThePointLimit) {
    EXPECT_EQ(point_limit_tree("1..32769"),
              Lines{"drivers/modbus/line1.yaml:7:11: error CF-414: template "
                    "\"meter_a\" expands to 65538 points, the limit is "
                    "65536"});
}

}  // namespace
}  // namespace scada::conf
