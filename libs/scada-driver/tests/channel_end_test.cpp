// The outputs that end with their channels (channel_end.h; #528, D-355).

#include "channel_end.h"

#include "scada/driver/compiled.h"
#include "scada/driver/reload.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::gone_outputs;
using detail::served_outputs;

// Channel `gpio` with the devices d1 and d2, each with the points in and
// lamp, and an output on its lamp.
CompiledDevice device(const std::string& name) {
    CompiledDevice made;
    made.name = name;
    made.points.resize(2);
    made.points[0].name = "in";
    made.points[1].name = "lamp";
    made.outputs.resize(1);
    made.outputs[0].name = name + "_cmd";
    made.outputs[0].point = 1;
    return made;
}

CompiledConfig config() {
    CompiledConfig made;
    made.channels.resize(1);
    made.channels[0].name = "gpio";
    made.channels[0].devices.push_back(device("d1"));
    made.channels[0].devices.push_back(device("d2"));
    return made;
}

const OutputAt FIRST{.channel = 0, .device = 0, .output = 0};
const OutputAt SECOND{.channel = 0, .device = 1, .output = 0};

TEST(ChannelEnd, TheSameOutputsStay) {
    EXPECT_EQ(served_outputs(config()), (std::vector<OutputAt>{FIRST, SECOND}));
    EXPECT_TRUE(gone_outputs(config(), config()).empty());
}

TEST(ChannelEnd, ARemovedOutputOrDeviceIsGone) {
    CompiledConfig now = config();
    now.channels[0].devices[0].outputs.clear();
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{FIRST});
    now = config();
    now.channels[0].devices.pop_back();
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{SECOND});
}

// Disabled is handled as removed (the owner's ruling on #528).
TEST(ChannelEnd, AnOutputDisabledWithItsDeviceOrChannelIsGone) {
    CompiledConfig now = config();
    now.channels[0].devices[1].enabled = false;
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{SECOND});
    now = config();
    now.channels[0].enabled = false;
    EXPECT_EQ(gone_outputs(config(), now),
              (std::vector<OutputAt>{FIRST, SECOND}));
    now = config();
    now.channels[0].not_run = "no backend";
    EXPECT_EQ(gone_outputs(config(), now),
              (std::vector<OutputAt>{FIRST, SECOND}));
}

// What the old configuration disabled was never driven, so it does not end,
// and one enabled now is new.
TEST(ChannelEnd, AnOutputThatWasDisabledDoesNotEnd) {
    CompiledConfig old = config();
    old.channels[0].devices[0].enabled = false;
    CompiledConfig now = config();
    now.channels.clear();
    EXPECT_EQ(gone_outputs(old, now), std::vector<OutputAt>{SECOND});
    EXPECT_TRUE(gone_outputs(old, config()).empty());
}

// The old line of an output that moved under its name has no writer.
TEST(ChannelEnd, AnOutputOnAnotherTargetLeavesItsOldLine) {
    CompiledConfig now = config();
    now.channels[0].devices[0].points[1].name = "horn";
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{FIRST});
    now = config();
    std::swap(now.channels[0].devices[0], now.channels[0].devices[1]);
    EXPECT_TRUE(gone_outputs(config(), now).empty());  // only the order
    now = config();
    now.channels[0].name = "gpio2";
    EXPECT_EQ(gone_outputs(config(), now),
              (std::vector<OutputAt>{FIRST, SECOND}));
}

// The line itself is the backend's data, so a key that may have moved it
// counts as moved (F1).
TEST(ChannelEnd, AnOutputWhoseKeysMayHaveMovedItsLineIsGone) {
    CompiledConfig now = config();
    now.channels[0].devices[0].outputs[0].digest.fill(1);
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{FIRST});
    now = config();
    now.channels[0].devices[1].digests.reset.fill(1);
    EXPECT_EQ(gone_outputs(config(), now), std::vector<OutputAt>{SECOND});
    now = config();
    now.channels[0].digests.reset.fill(1);
    EXPECT_EQ(gone_outputs(config(), now),
              (std::vector<OutputAt>{FIRST, SECOND}));
    // A key applied live moves nothing.
    now = config();
    now.channels[0].digests.live.fill(1);
    now.channels[0].devices[0].digests.live.fill(1);
    EXPECT_TRUE(gone_outputs(config(), now).empty());
}

}  // namespace
}  // namespace scada::driver
