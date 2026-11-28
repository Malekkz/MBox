// The point limit of an instance (CF-414, contract 1.3; decision D-114) at
// N: 65,536 points made and checked by every stage, so it has its own
// executable and time limit, apart from the unit tests of the expander. One
// past the limit is `limits_past_test.cpp` (#190).

#include "point_limit_tree.h"

#include <gtest/gtest.h>

namespace scada::conf {
namespace {

// 65,536 points are valid. The nodes made before them are bounded by the
// node limit of the tree (TheLimitsOfTheExpandedTree).
TEST(Expand, ThePointLimit) {
    EXPECT_EQ(point_limit_tree("1..32768").size(), 65536U);
}

}  // namespace
}  // namespace scada::conf
