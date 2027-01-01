// A `gpio` channel with outputs that needs a helper thread (driver interface
// contract 13.1, 13.5; #107 slice 107-g3d-1, D-411): refused before any line
// is requested or released, at an open and at a hand-over, with one ERROR
// record. On a kernel the test makes up (`gpio_fake_kernel.h`).

#include "channel_opener.h"
#include "gpio_fake_kernel.h"
#include "gpio_fixture.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/io/gpio_kernel.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace scada::io {
namespace {

using driver::HalStatus;
using driver::OpenKind;
using gpio::Bus;
using test::Fixture;
using test::input;

constexpr std::uint32_t LINES = 8;  // of the made-up chip
constexpr std::string_view LAMP =
    "          - { name: lamp, access: rw, storage: volatile, address: { "
    "line: 1, direction: output, at_start: safe } }\n";
constexpr std::string_view LAMP_CMD =
    "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, target: "
    "d1.lamp, no_feedback: true }\n";
constexpr std::string_view AUTO = "backend: gpio, chip: board";
constexpr std::string_view EVERY_CYCLE =
    "backend: gpio, chip: board, scan: every_cycle";
constexpr std::string_view HELPER = "backend: gpio, chip: board, scan: helper";
constexpr std::string_view NOT_ON_THIS_UNIT =
    "3|an output of this channel is not served: its lines are not driven|"
    "MESSAGE_ID=io-outputs-not-served|OUTPUT=lamp_cmd|CHANNEL=c1|"
    "REASON=channel not served on this unit: its chip needs a helper";

// An input and an output on a chip on the bus `bus`.
struct Lamp : Fixture {
    explicit Lamp(std::string_view channel, Bus bus)
        : Fixture(input("button", "0") + std::string(LAMP), channel, LAMP_CMD) {
        EXPECT_TRUE(compiled.status.ok()) << compiled.errors;
        kernel.add_chip("gpiochip0", "board", LINES);
        kernel.chip_model.at(0).bus = bus;
    }
};

std::size_t count_with(const std::vector<std::string>& records,
                       std::string_view part) {
    return static_cast<std::size_t>(
        std::ranges::count_if(records, [&](const std::string& each) {
            return each.find(part) != std::string::npos;
        }));
}

class GpioUnserved
    : public ::testing::TestWithParam<std::tuple<Bus, OpenKind>> {};

// At a START and at a REOPEN; the retries of the back-off add no record.
TEST_P(GpioUnserved, AnOutputOnAChipThatNeedsAHelperIsRefusedOnce) {
    const auto [bus, kind] = GetParam();
    Lamp fixture(AUTO, bus);
    EXPECT_EQ(fixture.open(kind), HalStatus::REFUSED);
    EXPECT_EQ(fixture.open(OpenKind::REOPEN), HalStatus::REFUSED);
    EXPECT_EQ(fixture.state, nullptr);
    EXPECT_TRUE(fixture.kernel.attempts_made.empty());
    EXPECT_EQ(fixture.kernel.open_chips, 0);
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(count_with(records, NOT_ON_THIS_UNIT), 1U);
    EXPECT_EQ(count_with(records, "io-gpio-channel-not-opened"), 0U);
}

INSTANTIATE_TEST_SUITE_P(
    Buses, GpioUnserved,
    ::testing::Combine(::testing::Values(Bus::I2C, Bus::SPI, Bus::USB,
                                         Bus::OTHER, Bus::UNKNOWN),
                       ::testing::Values(OpenKind::START, OpenKind::REOPEN)));

// A bus not known because a read of the system file system failed may be
// read at a retry: FAILED, not REFUSED (#675).
TEST(GpioUnservedOutputs, ABusThatCouldNotBeReadIsNotFinal) {
    Lamp fixture(AUTO, Bus::UNKNOWN);
    fixture.kernel.bus_unreadable = true;
    EXPECT_EQ(fixture.open(), HalStatus::FAILED);
    EXPECT_EQ(fixture.state, nullptr);
    // Read at the retry: the chip needs a helper, which is final.
    fixture.kernel.bus_unreadable = false;
    EXPECT_EQ(fixture.open(), HalStatus::REFUSED);
    // The records last: records_now() ends the logger the HAL writes to.
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(count_with(records, "its bus could not be read"), 1U);
    EXPECT_EQ(count_with(records, "REMEDY="), 1U);  // the REFUSED one only
}

// What is refused for good says how to fix it (#675).
TEST(GpioUnservedOutputs, TheRefusalNamesItsRemedy) {
    Lamp fixture(AUTO, Bus::I2C);
    EXPECT_EQ(fixture.open(), HalStatus::REFUSED);
    EXPECT_EQ(count_with(fixture.records_now(),
                         "REMEDY=fix the configuration or the unit, then "
                         "commit or restart scada-io"),
              1U);
}

TEST(GpioUnservedOutputs, AnExplicitHelperIsRefusedOnThePlatformBusToo) {
    Lamp fixture(HELPER, Bus::PLATFORM);
    // The compile already leaves such a channel out (CF-671's rule): the
    // backend's own rule is tested without that.
    fixture.compiled.config.channels.at(0).not_run.clear();
    fixture.compiled.config.channels.at(0).enabled = true;
    EXPECT_EQ(fixture.open(), HalStatus::REFUSED);
    EXPECT_TRUE(fixture.kernel.attempts_made.empty());
    EXPECT_EQ(count_with(fixture.records_now(),
                         "REASON=scan: helper: a helper thread serves no "
                         "outputs"),
              1U);
}

// Taken as given (CW-660), on a chip that may sleep too.
TEST(GpioUnservedOutputs, AnExplicitEveryCycleIsServed) {
    Lamp fixture(EVERY_CYCLE, Bus::I2C);
    EXPECT_EQ(fixture.open(), HalStatus::OK);
    // Closed before the records are read: records_now() ends the logger.
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    EXPECT_EQ(count_with(fixture.records_now(), "io-outputs-not-served"), 0U);
}

// The rule asks what the channel serves, not what an open would request: the
// stop step marks the outputs it does not write NOT_REQUESTED.
TEST(GpioUnservedOutputs, AnOutputNotRequestedIsStillOneOfTheChannels) {
    Lamp fixture(AUTO, Bus::I2C);
    fixture.compiled.config.channels.at(0)
        .devices.at(0)
        .outputs.at(0)
        .fail_safe.at_start = driver::AtStart::NOT_REQUESTED;
    EXPECT_EQ(fixture.open(), HalStatus::REFUSED);
    EXPECT_EQ(count_with(fixture.records_now(), NOT_ON_THIS_UNIT), 1U);
}

// An output of a disabled device is not served anywhere, so the channel is
// one of inputs, which a helper serves (D-407): it opens, with neither
// record.
TEST(GpioUnservedOutputs, ADisabledDevicesOutputIsNone) {
    Lamp fixture(AUTO, Bus::I2C);
    fixture.compiled.config.channels.at(0).devices.at(0).enabled = false;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_TRUE(
        fixture.hal->placement(fixture.channel(), *fixture.state).helper);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(count_with(records, "io-outputs-not-served"), 0U);
    EXPECT_EQ(count_with(records, "io-gpio-channel-not-opened"), 0U);
}

// A channel served on an expander, `every_cycle`, and its next version, `auto`.
struct ToAuto {
    ToAuto() {
        EXPECT_EQ(fixture.open(), HalStatus::OK);
        EXPECT_TRUE(next.status.ok()) << next.errors;
        fixture.kernel.events.clear();
    }
    [[nodiscard]] HalStatus release() const {
        std::array<driver::LineChange, 2> changes{};
        fixture.hal->classify_change(fixture.channel(), channel(), changes);
        return fixture.hal->release_lines(fixture.channel(), channel(), changes,
                                          *fixture.state);
    }
    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return next.config.channels.at(0);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes): a test's fixture
    Lamp fixture{EVERY_CYCLE, Bus::I2C};
    test::IoCompiled next = test::compile_io(test::io_tree(
        AUTO, input("button", "0") + std::string(LAMP), LAMP_CMD));
    // NOLINTEND(misc-non-private-member-variables-in-classes)
};

// The first half of a hand-over to such a version releases nothing, and says
// why itself.
TEST(GpioUnservedOutputs, AHandOverToThemIsRefusedBeforeAnyRelease) {
    ToAuto each;
    EXPECT_EQ(each.release(), HalStatus::REFUSED);
    EXPECT_TRUE(each.fixture.kernel.events.empty());
    each.fixture.hal->close_channel(each.fixture.channel(),
                                    *each.fixture.state);
    const std::vector<std::string> records = each.fixture.records_now();
    EXPECT_EQ(count_with(records, NOT_ON_THIS_UNIT), 1U);
    EXPECT_EQ(count_with(records, "io-gpio-channel-not-handed-over"), 0U);
}

// `tries` opens by `opener`, each refused, from `now` to the retry due after
// the last of them.
::testing::AssertionResult refused_until_the_next_try(
    driver::detail::ChannelOpener& opener, std::int64_t& now, int tries) {
    for (int each = 0; each < tries; ++each) {
        const std::int64_t next = opener.poll(now);
        if (next <= now || next >= driver::NEVER_NS) {
            return ::testing::AssertionFailure() << "no retry due: " << next;
        }
        now = next;
    }
    return ::testing::AssertionSuccess();
}

// The retries of the framework's own opener, by its back-off (13.5): one
// record for as long as the reason stays the same, however many opens are
// refused; a new one only when it changed, as when the chip went and came
// back. No line is requested by any of them. In one process with the opener,
// since no chip of gpio-sim is off the platform bus.
TEST(GpioUnservedOutputs, TheOpenersRetriesRecordEachReasonOnce) {
    constexpr int RETRIES = 6;
    Lamp fixture(AUTO, gpio::Bus::I2C);
    driver::detail::ChannelOpener opener(
        *fixture.hal, fixture.compiled.config.channels, fixture.clock);
    std::int64_t now = 1;
    ASSERT_TRUE(refused_until_the_next_try(opener, now, RETRIES));
    const std::vector<test::FakeChip> chips = fixture.kernel.chip_model;
    fixture.kernel.chip_model.clear();  // the chip goes: ABSENT
    ASSERT_TRUE(refused_until_the_next_try(opener, now, RETRIES));
    fixture.kernel.chip_model = chips;  // and comes back
    ASSERT_TRUE(refused_until_the_next_try(opener, now, RETRIES));
    EXPECT_TRUE(fixture.kernel.attempts_made.empty());
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(count_with(records, NOT_ON_THIS_UNIT), 2U);
    EXPECT_EQ(count_with(records, "io-gpio-channel-not-opened"), 1U);
}

// The fallback's REOPEN is then refused for the same reason: no second
// record.
TEST(GpioUnservedOutputs, TheFallbackOfARefusedHandOverAddsNoRecord) {
    ToAuto each;
    EXPECT_EQ(each.release(), HalStatus::REFUSED);
    each.fixture.hal->close_channel(each.fixture.channel(),
                                    *each.fixture.state);
    each.fixture.state.reset();
    EXPECT_EQ(each.fixture.hal->open_channel(each.channel(), OpenKind::REOPEN,
                                             each.fixture.state),
              HalStatus::REFUSED);
    EXPECT_EQ(count_with(each.fixture.records_now(), "io-outputs-not-served"),
              1U);
}

}  // namespace
}  // namespace scada::io
