// The short names of configuration schemas contract 12.3, pinned: a name
// kept whole at its limit, and one byte above it shortened. The expected
// digits were computed apart from this code, from SHA-256 of
// "<kind>:<name>". Invented names only.

#include "short_names.h"

#include <gtest/gtest.h>

#include <string>

namespace scada::conf {
namespace {

TEST(ShortNames, AChannelNameOfAtMost15BytesIsKept) {
    EXPECT_EQ(channel_short_name("line1"), "line1");
    EXPECT_EQ(channel_short_name("abcdefghijklmno"), "abcdefghijklmno");
}

TEST(ShortNames, ALongerChannelNameKeepsSixBytesAndAHash) {
    EXPECT_EQ(channel_short_name("abcdefghijklmnop"), "abcdef-e7870b2d");
    EXPECT_EQ(channel_short_name("inverters_field_north"), "invert-3d5bd80c");
    EXPECT_EQ(channel_short_name("inverters_field_north").size(),
              CHANNEL_SHORT_BYTES);
}

TEST(ShortNames, ATaskNameOfAtMost12BytesIsKept) {
    EXPECT_EQ(task_short_name("normal"), "normal");
    EXPECT_EQ(task_short_name("abcdefghijkl"), "abcdefghijkl");
}

TEST(ShortNames, ALongerTaskNameKeepsThreeBytesAndAHash) {
    EXPECT_EQ(task_short_name("abcdefghijklm"), "abc-7dc077cc");
    EXPECT_EQ(task_short_name("pressure_control"), "pre-5ec5849d");
    EXPECT_EQ(task_short_name("pressure_control").size(), TASK_SHORT_BYTES);
}

// The kind is hashed: one long name gives other digits as a channel and as
// a task, and a name is never equal to a shortened one (it has no `-`).
TEST(ShortNames, TheKindIsPartOfTheHash) {
    const std::string as_channel =
        short_name("channel", "abcdefghijklmnop", 12);
    const std::string as_task = short_name("task", "abcdefghijklmnop", 12);
    EXPECT_NE(as_channel, as_task);
    EXPECT_EQ(as_channel.substr(0, 4), as_task.substr(0, 4));
}

}  // namespace
}  // namespace scada::conf
