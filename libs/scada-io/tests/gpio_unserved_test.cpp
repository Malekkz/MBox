// A `gpio` channel with outputs that needs a helper thread (driver interface
// contract 13.1, 13.5; #107 slice 107-g3d-1, D-411): refused before any line
// is requested or released, at an open and at a hand-over, with one ERROR
// record. On a kernel the test makes up (`gpio_fake_kernel.h`).

#include "gpio_fake_kernel.h"
#include "gpio_fixture.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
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
        runs(compiled.config.channels.at(0));
        kernel.add_chip("gpiochip0", "board", LINES);
        kernel.chip_model.at(0).bus = bus;
    }
    // The compile refuses every `gpio` output until 107-g3d-2: `not_run`,
    // and the channel disabled. The backend's own rule is tested without that.
    static void runs(driver::CompiledChannel& channel) {
        channel.not_run.clear();
        channel.enabled = true;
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
    EXPECT_EQ(count_with(fixture.records_now(), "its bus could not be read"),
              1U);
    // Read at the retry: the chip needs a helper, which is final.
    fixture.kernel.bus_unreadable = false;
    EXPECT_EQ(fixture.open(), HalStatus::REFUSED);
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
    EXPECT_EQ(count_with(fixture.records_now(), "io-outputs-not-served"), 0U);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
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
    const std::vector<std::string> records = fixture.records_now();
    EXPECT_EQ(count_with(records, "io-outputs-not-served"), 0U);
    EXPECT_EQ(count_with(records, "io-gpio-channel-not-opened"), 0U);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
}

// A channel served on an expander, `every_cycle`, and its next version, `auto`.
struct ToAuto {
    ToAuto() {
        EXPECT_EQ(fixture.open(), HalStatus::OK);
        EXPECT_TRUE(next.status.ok()) << next.errors;
        Lamp::runs(next.config.channels.at(0));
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
