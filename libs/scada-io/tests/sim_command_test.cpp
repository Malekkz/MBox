// The control tool's commands (driver interface contract 14; #107, D-307):
// each form, and each way a line is refused.

#include "scada/io/sim_command.h"

#include <gtest/gtest.h>

#include <string>
#include <variant>

namespace scada::io::sim {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

TEST(IoSimCommand, EachFormIsParsed) {
    const Command set = parse_command("set c1 in0 -2.5");
    ASSERT_TRUE(std::holds_alternative<SetInput>(set));
    EXPECT_EQ(std::get<SetInput>(set).channel, "c1");
    EXPECT_EQ(std::get<SetInput>(set).line, "in0");
    EXPECT_EQ(std::get<SetInput>(set).value, -2.5);

    const Command clear = parse_command("clear  c1   5");
    ASSERT_TRUE(std::holds_alternative<ClearInput>(clear));
    EXPECT_EQ(std::get<ClearInput>(clear).line, "5");

    const Command open = parse_command("open c1 absent");
    ASSERT_TRUE(std::holds_alternative<SetOpen>(open));
    EXPECT_EQ(std::get<SetOpen>(open).fault, OpenFault::ABSENT);
    EXPECT_EQ(std::get<SetOpen>(parse_command("open c1 failed")).fault,
              OpenFault::FAILED);
    EXPECT_EQ(std::get<SetOpen>(parse_command("open c1 ok")).fault,
              OpenFault::NONE);
    EXPECT_EQ(std::get<SetOpen>(parse_command("open c1 refused")).fault,
              OpenFault::REFUSED);  // #675

    EXPECT_TRUE(std::get<SetCalls>(parse_command("calls c1 failed")).failed);
    EXPECT_FALSE(std::get<SetCalls>(parse_command("calls c1 ok")).failed);

    const Command delay = parse_command("delay c1 safe 4000");
    ASSERT_TRUE(std::holds_alternative<SetDelay>(delay));
    EXPECT_EQ(std::get<SetDelay>(delay).call, Call::SAFE);
    EXPECT_EQ(std::get<SetDelay>(delay).ms, 4000U);

    const Command writes = parse_command("writes c1 lamp refuse");
    ASSERT_TRUE(std::holds_alternative<SetWrites>(writes));
    EXPECT_EQ(std::get<SetWrites>(writes).mode, WriteMode::REFUSE);

    EXPECT_FALSE(std::get<Read>(parse_command("report c1")).levels);
    EXPECT_TRUE(std::get<Read>(parse_command("levels c1")).levels);
}

TEST(IoSimCommand, TheLongestNamesAreTaken) {
    const std::string name(MAX_NAME_BYTES, 'n');
    const Command set = parse_command("set " + name + " " + name + " 1");
    ASSERT_TRUE(std::holds_alternative<SetInput>(set));
    EXPECT_EQ(std::get<SetInput>(set).line, name);
}

class IoSimCommandRefuses : public ::testing::TestWithParam<const char*> {};

TEST_P(IoSimCommandRefuses, WithAReason) {
    const Command command = parse_command(GetParam());
    ASSERT_TRUE(std::holds_alternative<CommandError>(command));
    EXPECT_FALSE(std::get<CommandError>(command).message.empty());
}

INSTANTIATE_TEST_SUITE_P(
    Lines, IoSimCommandRefuses,
    ::testing::Values("", "   ", "unknown c1", "set c1 in0", "set c1 in0 1 2",
                      "set c1 in0 nan", "set c1 in0 inf", "set c1 in0 1e3",
                      "set c1 in0 +1", "set c1 in0 x", "clear c1", "open c1",
                      "open c1 maybe", "calls c1 slow", "delay c1 read",
                      "delay c1 read 4001", "delay c1 read -1",
                      "delay c1 other 5", "writes c1 lamp later", "report",
                      "report c1 extra", "set c\x01 in0 1", "set c1 in\x7f 1",
                      "set c1 lamp\tx 1",
                      "set 01234567890123456789012345678901 l 1",
                      "set c 01234567890123456789012345678901 1"));

TEST(IoSimCommand, ALineOverTheLimitIsRefused) {
    const std::string line = "report c1" + std::string(MAX_COMMAND_BYTES, ' ');
    EXPECT_TRUE(std::holds_alternative<CommandError>(parse_command(line)));
}

// An unknown verb is echoed in the reason with its control bytes escaped,
// so the reason never carries one to a terminal or a log.
TEST(IoSimCommand, AnUnknownVerbIsEchoedWithControlBytesEscaped) {
    const Command command =
        parse_command(std::string("re\x1b[2Jport\x7f\x01 c1"));
    ASSERT_TRUE(std::holds_alternative<CommandError>(command));
    EXPECT_EQ(std::get<CommandError>(command).message,
              "no command re\\x1b[2Jport\\x7f\\x01");
    const Command high = parse_command(std::string("\xc3\xa9 c1"));
    ASSERT_TRUE(std::holds_alternative<CommandError>(high));
    EXPECT_EQ(std::get<CommandError>(high).message, "no command \\xc3\\xa9");
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io::sim
