// The checker of scada-trace-lines' records on records written by hand, each
// rule with an order that breaks it (#107 slice 107-g3d-2, D-411). On lines
// of the kernel it is checked by gpio_sim_order_test.cpp.

#include "line_order.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace scada::test {
namespace {

using Records = std::vector<std::string>;

constexpr unsigned LAMP = 4;

Records violations(const Records& records) {
    return order_violations(records, safe_when_on(LAMP));
}
Records violations_of_a_hold(const Records& records) {
    return order_violations(records, LineRule{.offset = LAMP, .safe = {}});
}

TEST(LineOrder, TheOrdersOfTheProductBreakNothing) {
    EXPECT_EQ(violations({"request 4 as-is", "config 4 out=0", "set 4 0",
                          "set 4 1", "close 4 1"}),
              Records{});
    EXPECT_EQ(violations({"request 4 output out=1", "set 4 1", "exit 4 1"}),
              Records{});
    // `active_low`: on is the low level.
    EXPECT_EQ(violations({"request 4 output out=1 active-low", "set 4 0",
                          "set 4 1", "close 4 0"}),
              Records{});
    // A line given up is free to be requested again.
    EXPECT_EQ(violations({"request 4 as-is", "config 4 out=0", "set 4 1",
                          "close 4 1", "request 4 as-is active-low",
                          "config 4 out=1 active-low", "set 4 1", "close 4 0"}),
              Records{});
}

TEST(LineOrder, AnotherLinesRecordsSayNothing) {
    EXPECT_EQ(violations({"request 5 output out=0", "busy 5", "close 5 0"}),
              Records{});
}

TEST(LineOrder, ALineGivenUpWithoutItsSafeWrite) {
    const Records without{"line 4: given up without its safe write"};
    EXPECT_EQ(violations({"request 4 output out=0", "close 4 0"}), without);
    EXPECT_EQ(violations({"request 4 output out=0", "set 4 0", "close 4 0"}),
              without);
    // The level being right is not enough, nor is a safe value written
    // before another.
    EXPECT_EQ(violations({"request 4 output out=1", "close 4 1"}), without);
    EXPECT_EQ(violations({"request 4 output out=1", "set 4 1", "set 4 0",
                          "close 4 0"}),
              without);
    EXPECT_EQ(violations({"request 4 output out=0", "exit 4 0"}), without);
}

TEST(LineOrder, ALineGivenUpAtAnotherLevel) {
    const Records other{
        "line 4: given up at another level than the last value's"};
    EXPECT_EQ(violations({"request 4 output out=0", "set 4 1", "close 4 0"}),
              other);
    EXPECT_EQ(violations({"request 4 output out=0", "set 4 1", "close 4 ?"}),
              other);
    EXPECT_EQ(violations({"request 4 output out=0 active-low", "set 4 1",
                          "close 4 1"}),
              other);
}

TEST(LineOrder, ALineRequestedBeforeItIsGivenUp) {
    EXPECT_EQ(
        violations({"request 4 output out=0", "busy 4", "set 4 1", "close 4 1",
                    "request 4 output out=1", "set 4 1", "close 4 1"}),
        Records{"line 4: requested before its holder gave it up"});
    EXPECT_EQ(violations({"request 4 output out=0", "request 4 output out=0",
                          "set 4 1", "close 4 1"}),
              Records{"line 4: requested again while it was held"});
}

TEST(LineOrder, AConfigurationTooManyOrTooLate) {
    EXPECT_EQ(violations({"request 4 as-is", "config 4 out=0", "config 4 out=0",
                          "set 4 1", "close 4 1"}),
              Records{"line 4: configured again"});
    EXPECT_EQ(violations({"request 4 as-is", "config 4 out=0", "set 4 0",
                          "config 4 out=1", "set 4 1", "close 4 1"}),
              Records{"line 4: configured after a write"});
    EXPECT_EQ(violations({"request 4 output out=0", "config 4 out=1", "set 4 1",
                          "close 4 1"}),
              Records{"line 4: configured, though it was requested as an "
                      "output"});
    EXPECT_EQ(violations({"request 4 as-is", "set 4 1", "close 4 1"}),
              Records{"line 4: written before it was made an output"});
    EXPECT_EQ(
        violations({"request 4 as-is", "config 4", "set 4 1", "close 4 1"}),
        Records{"line 4: made an output without its level"});
}

TEST(LineOrder, AHoldIsLeftAtTheLevelItHas) {
    EXPECT_EQ(violations_of_a_hold({"request 4 as-is", "config 4 out=1",
                                    "set 4 0", "close 4 0"}),
              Records{});
    EXPECT_EQ(violations_of_a_hold(
                  {"request 4 as-is", "config 4 out=1", "close 4 1"}),
              Records{});
    EXPECT_EQ(
        violations_of_a_hold(
            {"request 4 as-is", "config 4 out=1", "close 4 0"}),
        Records{"line 4: given up at another level than the last value's"});
}

// SIGKILL: a missing `exit` is expected, and one that is there is not judged.
// What the program did before is.
TEST(LineOrder, AKilledProgramNeedNotGiveUpItsLines) {
    const Records held{"request 4 output out=0", "set 4 0"};
    EXPECT_EQ(violations(held),
              Records{"line 4: still held at the program's end"});
    EXPECT_EQ(order_violations(held, safe_when_on(LAMP), ProgramEnd::KILLED),
              Records{});
    EXPECT_EQ(
        order_violations({"request 4 output out=0", "set 4 0", "exit 4 0"},
                         safe_when_on(LAMP), ProgramEnd::KILLED),
        Records{});
    EXPECT_EQ(order_violations({"request 4 output out=0", "close 4 0"},
                               safe_when_on(LAMP), ProgramEnd::KILLED),
              Records{"line 4: given up without its safe write"});
}

TEST(LineOrder, TheRecordsAreTheLinesPrinted) {
    EXPECT_EQ(records_of("request 4 as-is\nclose 4 1\n"),
              (Records{"request 4 as-is", "close 4 1"}));
    EXPECT_EQ(records_of(""), Records{});
}

}  // namespace
}  // namespace scada::test
