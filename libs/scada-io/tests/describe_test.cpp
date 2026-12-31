// The compile of the `io` keys (configuration schemas contract annex B,
// 0.26; #107, D-305, D-307, D-308): each key, and each code of B.5 with the
// tree that gives it and one that does not.

#include "io_fixture.h"
#include "scada/conf/diagnostic.h"
#include "scada/driver/compiled.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/raw_value.h"
#include "scada/io/binding.h"
#include "scada/io/io_hal.h"
#include "scada/io/profile.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using test::compile_io;
using test::io_tree;
using test::IoCompiled;

constexpr const char* SIM = "backend: simulator";

// An input `button` on line 3 and an output line `lamp` on line 5, which
// output `lamp_cmd` targets with `at_start`.
std::string lamp_tree(const std::string& at_start = "safe",
                      const std::string& channel = SIM) {
    return io_tree(
        channel,
        "          - { name: button, address: { line: 3, direction: input } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: " +
            at_start + " } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n");
}

const driver::CompiledDevice& device_of(const IoCompiled& compiled) {
    return compiled.config.channels.at(0).devices.at(0);
}

TEST(IoDescribe, ASimulatorChannelCompilesItsLinesAndOutput) {
    const IoCompiled compiled = compile_io(lamp_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledChannel& channel = compiled.config.channels.at(0);
    const ChannelBinding* binding = channel_binding(channel);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->backend, Backend::SIMULATOR);
    EXPECT_EQ(binding->scan, Scan::AUTO);
    EXPECT_TRUE(channel.not_run.empty());
    const driver::CompiledDevice& device = device_of(compiled);
    const PointBinding* button = point_binding(device.points.at(0));
    const PointBinding* lamp = point_binding(device.points.at(1));
    ASSERT_NE(button, nullptr);
    ASSERT_NE(lamp, nullptr);
    EXPECT_EQ(button->line_offset, 3U);
    EXPECT_EQ(button->direction, Direction::INPUT);
    EXPECT_EQ(lamp->line_offset, 5U);
    EXPECT_EQ(lamp->direction, Direction::OUTPUT);
    EXPECT_EQ(device.points.at(0).rules.raw_kind, driver::RawKind::BOOL);
    EXPECT_EQ(device.points.at(0).rules.raw_width, 1U);
    const driver::CompiledOutput& output = device.outputs.at(0);
    EXPECT_EQ(output.fail_safe.at_start, driver::AtStart::SAFE);
    EXPECT_EQ(output.value.size, 0U);  // a single: on and off
    EXPECT_EQ(output.on.steps[0].pattern, 1U);
    EXPECT_EQ(output.off.steps[0].pattern, 0U);
}

void expect_on_only(const driver::CompiledOutput& output) {
    SCOPED_TRACE(output.name);
    EXPECT_EQ(output.on.size, 1U);
    EXPECT_EQ(output.off.size, 0U);
    EXPECT_TRUE(output.on_only);
}

// The lists each kind needs (DI 8.3): a pulse and a trigger are on-only,
// a setpoint writes its value.
TEST(IoDescribe, EachKindGetsTheListsItNeeds) {
    const IoCompiled compiled = compile_io(test::io_tree(
        SIM,
        "          - { name: p, access: rw, storage: volatile, address: { "
        "line: 1, direction: output, at_start: hold } }\n"
        "          - { name: t, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: hold } }\n"
        "          - { name: s, access: rw, storage: volatile, address: { "
        "line: 3, direction: output, at_start: hold } }\n",
        "  - { name: p_cmd, area: a, safe_state: hold, kind: pulse, "
        "target: d1.p, no_feedback: true }\n"
        "  - { name: t_cmd, area: a, safe_state: hold, kind: trigger, "
        "target: d1.t, no_feedback: true }\n"
        "  - { name: s_cmd, area: a, safe_state: hold, kind: setpoint, "
        "target: d1.s, no_feedback: true }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledDevice& device = device_of(compiled);
    expect_on_only(device.outputs.at(0));
    expect_on_only(device.outputs.at(1));
    const driver::CompiledOutput& setpoint = device.outputs.at(2);
    EXPECT_EQ(setpoint.value.size, 1U);
    EXPECT_EQ(setpoint.value.steps[0].carries,
              driver::WriteStep::Carries::VALUE);
    EXPECT_EQ(setpoint.on.size, 0U);
}

TEST(IoDescribe, AtStartHoldIsCompiledAndNoneIsRefusedByTheFramework) {
    const IoCompiled hold = compile_io(lamp_tree("hold"));
    ASSERT_TRUE(hold.status.ok()) << hold.errors;
    EXPECT_EQ(device_of(hold).outputs.at(0).fail_safe.at_start,
              driver::AtStart::HOLD);
    const IoCompiled none = compile_io(io_tree(
        SIM,
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    EXPECT_FALSE(none.status.ok());
    EXPECT_NE(none.errors.find("CF-642"), std::string::npos) << none.errors;
}

// CW-664 (B.1, B.5): every simulator channel, naming outputs too.
TEST(IoDescribe, ASimulatorChannelGivesCw664) {
    const IoCompiled compiled = compile_io(lamp_tree());
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    EXPECT_NE(compiled.warnings.find("CW-664"), std::string::npos);
    EXPECT_NE(compiled.warnings.find(
                  "channel c1: simulated: inputs are not read from and "
                  "outputs are not written to hardware"),
              std::string::npos)
        << compiled.warnings;
}

// An `io` tree of simulator channels with `points` points, 1,000 a channel;
// the first is an output when `output`.
std::string tree_of(std::size_t points, bool output) {
    constexpr std::size_t PER_CHANNEL = 1'000;
    std::string text = "channels:\n";
    for (std::size_t point = 0; point < points; ++point) {
        const std::size_t line = point % PER_CHANNEL;
        if (line == 0) {
            const std::string name = "c" + std::to_string(point / PER_CHANNEL);
            text.append("  - protocol: io\n    file: drivers/io/")
                .append(name)
                .append(".yaml\n    channel: { name: ")
                .append(name)
                .append(", backend: simulator }\n    devices:\n      - name: ")
                .append(name)
                .append("d\n        points:\n");
        }
        const bool drives = output && point == 0;
        text.append("          - { name: p")
            .append(std::to_string(line))
            .append(drives ? ", access: rw, storage: volatile" : "")
            .append(", address: { line: ")
            .append(std::to_string(line))
            .append(drives ? ", direction: output, at_start: hold } }\n"
                           : ", direction: input } }\n");
    }
    if (output) {
        text +=
            "outputs:\n"
            "  - { name: o, area: a, safe_state: off, kind: single, target: "
            "c0d.p0, no_feedback: true }\n";
    }
    return text;
}

// CF-667 and CW-668 (B.5, D-355): the size from which a file with an output
// may not be read in time at a generation change, and the one above which it
// is not. A file without an output has no such limit.
TEST(IoDescribe, ALargeFileWithAnOutputIsWarnedOfAndThenRefused) {
    const IoCompiled fits = compile_io(tree_of(POINTS_WARNED - 1, true));
    EXPECT_TRUE(fits.status.ok()) << fits.errors;
    EXPECT_EQ(fits.warnings.find("CW-668"), std::string::npos);
    const IoCompiled warned = compile_io(tree_of(POINTS_WARNED, true));
    EXPECT_TRUE(warned.status.ok()) << warned.errors;
    EXPECT_NE(warned.warnings.find("CW-668"), std::string::npos);
    const IoCompiled most = compile_io(tree_of(MAX_POINTS_WITH_OUTPUTS, true));
    EXPECT_TRUE(most.status.ok()) << most.errors;
    const IoCompiled refused =
        compile_io(tree_of(MAX_POINTS_WITH_OUTPUTS + 1, true));
    EXPECT_FALSE(refused.status.ok());
    EXPECT_NE(refused.errors.find("CF-667"), std::string::npos)
        << refused.errors;
    const IoCompiled inputs =
        compile_io(tree_of(MAX_POINTS_WITH_OUTPUTS + 1, false));
    EXPECT_TRUE(inputs.status.ok()) << inputs.errors;
    EXPECT_EQ(inputs.warnings.find("CW-668"), std::string::npos);
}

// CW-660 (B.1): `scan: every_cycle` given explicitly; `auto` and `helper`
// give nothing.
TEST(IoDescribe, AnExplicitEveryCycleGivesCw660) {
    const IoCompiled every =
        compile_io(lamp_tree("safe", "backend: simulator, scan: every_cycle"));
    ASSERT_TRUE(every.status.ok()) << every.errors;
    EXPECT_NE(every.warnings.find("CW-660"), std::string::npos);
    EXPECT_EQ(channel_binding(every.config.channels.at(0))->scan,
              Scan::EVERY_CYCLE);
    for (const char* scan : {"auto", "helper"}) {
        const IoCompiled other = compile_io(lamp_tree(
            "safe", std::string("backend: simulator, scan: ") + scan));
        ASSERT_TRUE(other.status.ok()) << other.errors;
        EXPECT_EQ(other.warnings.find("CW-660"), std::string::npos) << scan;
    }
}

// A chip named by number or by a /dev/ path can name another chip after a
// reboot (B.1, 0.26.1): CF-666. A label that only starts like one is a label.
TEST(IoDescribe, AChipNamedByNumberOrPathGivesCf666) {
    for (const std::string chip :
         {"gpiochip0", "gpiochip12", "/dev/gpiochip0", "/dev/board-gpio"}) {
        SCOPED_TRACE(chip);
        const IoCompiled compiled =
            compile_io(lamp_tree("safe", "backend: gpio, chip: " + chip));
        EXPECT_FALSE(compiled.status.ok());
        EXPECT_NE(compiled.errors.find("CF-666"), std::string::npos);
        EXPECT_NE(compiled.errors.find("channel c1: chip " + chip +
                                       ": name the chip by its label, not "
                                       "by number or path"),
                  std::string::npos)
            << compiled.errors;
    }
}

TEST(IoDescribe, AChipLabelThatLooksLikeANumberIsALabel) {
    for (const std::string chip : {"gpiochip", "gpiochip0a", "board-gpio"}) {
        SCOPED_TRACE(chip);
        const IoCompiled compiled =
            compile_io(lamp_tree("safe", "backend: gpio, chip: " + chip));
        EXPECT_TRUE(compiled.status.ok()) << compiled.errors;
    }
}

// The kernel's GPIO name field holds 31 bytes and the NUL (D-345): a chip
// label of 32 bytes or more is CF-669 at validation (B.1; D-387), counted
// in bytes, so 16 two-byte characters are refused as 32 ASCII ones are.
TEST(IoDescribe, AChipLabelTooLongForTheKernelGivesCf669) {
    const std::string fits(GPIO_NAME_BYTES - 1, 'g');
    EXPECT_TRUE(compile_io(lamp_tree("safe", "backend: gpio, chip: " + fits))
                    .status.ok());
    std::string wide;
    for (std::size_t each = 0; each < GPIO_NAME_BYTES / 2; ++each) {
        wide += "\u00e9";  // é: two bytes in UTF-8
    }
    for (const std::string& chip :
         {std::string(GPIO_NAME_BYTES, 'g'), std::string(64, 'g'), wide}) {
        SCOPED_TRACE(chip);
        const IoCompiled compiled =
            compile_io(lamp_tree("safe", "backend: gpio, chip: " + chip));
        EXPECT_FALSE(compiled.status.ok());
        EXPECT_NE(compiled.errors.find("CF-669"), std::string::npos)
            << compiled.errors;
        EXPECT_NE(compiled.errors.find("channel c1: chip \"" + chip +
                                       "\" is longer than 31 bytes"),
                  std::string::npos)
            << compiled.errors;
    }
}

// CF-669 echoes the name as other codes echo a value from the file: quoted,
// and cut after conf::MAX_QUOTED_BYTES (the systems review of PR 618).
TEST(IoDescribe, ACf669NameIsQuotedAndCut) {
    const IoCompiled cut = compile_io(
        lamp_tree("safe", "backend: gpio, chip: " + std::string(1000, 'g')));
    EXPECT_NE(cut.errors.find("channel c1: chip \"" +
                              std::string(conf::MAX_QUOTED_BYTES, 'g') +
                              "\"... is longer than 31 bytes"),
              std::string::npos)
        << cut.errors;
}

// The same for a line given by name (B.2; D-387); a line given by its
// offset is a number and has no such limit.
TEST(IoDescribe, ALineNameTooLongForTheKernelGivesCf669) {
    const auto tree = [](const std::string& line) {
        return io_tree("backend: gpio, chip: board-gpio",
                       "          - { name: button, address: { line: " + line +
                           ", direction: input } }\n");
    };
    EXPECT_TRUE(
        compile_io(tree(std::string(GPIO_NAME_BYTES - 1, 'l'))).status.ok());
    EXPECT_TRUE(compile_io(tree("1023")).status.ok());
    const std::string long_name(GPIO_NAME_BYTES, 'l');
    const IoCompiled compiled = compile_io(tree(long_name));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(compiled.errors.find("CF-669"), std::string::npos)
        << compiled.errors;
    EXPECT_NE(compiled.errors.find("channel c1: line \"" + long_name +
                                   "\" is longer than 31 bytes"),
              std::string::npos)
        << compiled.errors;
}

// The channels of the analog tests: both kinds that take `channel`.
constexpr std::array<const char*, 2> ANALOG_CHANNELS = {
    SIM, "backend: iio, device: adc0"};

// Analog point `v` on `channel`, with `keys` added to its address.
IoCompiled compile_analog(const char* channel, const std::string& keys) {
    return compile_io(io_tree(
        channel, "          - { name: v, address: { channel: in_voltage0" +
                     keys + " } }\n"));
}

// Refused with `code` and `text` in its errors, and without `absent`.
::testing::AssertionResult refused_with(const IoCompiled& compiled,
                                        std::string_view code,
                                        std::string_view text,
                                        std::string_view absent = "CF-000") {
    if (compiled.status.ok()) {
        return ::testing::AssertionFailure() << "accepted";
    }
    const bool has = compiled.errors.find(code) != std::string::npos &&
                     compiled.errors.find(text) != std::string::npos;
    if (!has || compiled.errors.find(absent) != std::string::npos) {
        return ::testing::AssertionFailure() << compiled.errors;
    }
    return ::testing::AssertionSuccess();
}

// The analog rule `v` compiled to, if any.
std::optional<driver::AnalogRule> analog_of(const IoCompiled& compiled) {
    if (!compiled.status.ok() || compiled.config.channels.empty() ||
        compiled.config.channels[0].devices.empty() ||
        compiled.config.channels[0].devices[0].points.empty()) {
        return std::nullopt;
    }
    return compiled.config.channels[0].devices[0].points[0].rules.analog;
}

// `filter` and `clamp` of an analog input are accepted on both channel
// kinds that take `channel`, and compiled to the framework's analog rule,
// which clamps the scaled value and then filters it (B.2; DI 5.1, D-412).
// CF-670 (D-405) is withdrawn.
// One address's keys and the analog rule they compile to.
struct AnalogCase {
    const char* keys;
    std::int64_t filter_ns;
    bool clamp;
    double min;
    double max;
};

// `v` on `channel` with `each.keys` compiles, with no CF-670, to the rule
// `each` gives.
::testing::AssertionResult compiles_to(const char* channel,
                                       const AnalogCase& each) {
    const IoCompiled compiled = compile_analog(channel, each.keys);
    if (!compiled.status.ok() ||
        compiled.errors.find("CF-670") != std::string::npos) {
        return ::testing::AssertionFailure() << compiled.errors;
    }
    const std::optional<driver::AnalogRule> rule = analog_of(compiled);
    if (!rule.has_value()) {
        return ::testing::AssertionFailure() << "no analog rule";
    }
    if (rule->filter_ns != each.filter_ns || rule->clamp != each.clamp ||
        rule->min != each.min || rule->max != each.max) {
        return ::testing::AssertionFailure()
               << "filter_ns " << rule->filter_ns << " clamp " << rule->clamp
               << " [" << rule->min << ", " << rule->max << "]";
    }
    return ::testing::AssertionSuccess();
}

TEST(IoDescribe, AFilterAndAClampCompileToTheAnalogRule) {
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    const std::array<AnalogCase, 5> cases = {{
        {", filter: 1ms", NS_PER_MS, false, 0, 0},
        {", filter: 60s", 60'000 * NS_PER_MS, false, 0, 0},
        {", clamp: [0, 5]", 0, true, 0, 5},
        {", clamp: [-1, -1]", 0, true, -1, -1},
        {", filter: 1s, clamp: [0, 5]", 1'000 * NS_PER_MS, true, 0, 5},
    }};
    for (const char* channel : ANALOG_CHANNELS) {
        for (const AnalogCase& each : cases) {
            EXPECT_TRUE(compiles_to(channel, each)) << channel << each.keys;
        }
    }
}

// Neither key, or `filter: 0ms`, the default: no analog rule, so the point
// is processed as before.
TEST(IoDescribe, AFilterOfZeroIsNoAnalogRule) {
    for (const char* channel : ANALOG_CHANNELS) {
        SCOPED_TRACE(channel);
        for (const char* keys : {"", ", filter: 0ms"}) {
            const IoCompiled compiled = compile_analog(channel, keys);
            ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
            EXPECT_FALSE(analog_of(compiled).has_value()) << keys;
        }
    }
}

// A bad `filter` or `clamp` is CF-641 (B.2), and no other code.
TEST(IoDescribe, ABadFilterOrClampIsCf641Alone) {
    for (const char* channel : ANALOG_CHANNELS) {
        for (const char* bad : {", filter: 61s", ", clamp: [5, 0]",
                                ", clamp: [0]", ", clamp: x"}) {
            EXPECT_TRUE(refused_with(compile_analog(channel, bad), "CF-641", "",
                                     "CF-670"))
                << channel << bad;
        }
    }
}

// CF-662 (B.2): two points on one line of a channel.
TEST(IoDescribe, TwoPointsOnOneLineGiveCf662) {
    const IoCompiled compiled = compile_io(io_tree(
        SIM,
        "          - { name: a, address: { line: 3, direction: input } }\n"
        "          - { name: b, address: { line: 3, direction: input } }\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(compiled.errors.find("CF-662"), std::string::npos);
    EXPECT_NE(compiled.errors.find("points a and b use line 3"),
              std::string::npos)
        << compiled.errors;
    // A name and an offset are not compared: the chip's names are known
    // only at run time.
    const IoCompiled apart = compile_io(io_tree(
        SIM,
        "          - { name: a, address: { line: 3, direction: input } }\n"
        "          - { name: b, address: { line: x3, direction: input } }\n"));
    EXPECT_TRUE(apart.status.ok()) << apart.errors;
}

// CF-663 (B.2; D-308): an output line that no output targets; an input
// line without an output is accepted.
TEST(IoDescribe, AnOutputLineNoOutputTargetsGivesCf663) {
    const IoCompiled compiled = compile_io(io_tree(
        SIM,
        "          - { name: spare, access: rw, storage: volatile, address: { "
        "line: 7, direction: output, at_start: hold } }\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(compiled.errors.find("CF-663"), std::string::npos);
    EXPECT_NE(compiled.errors.find(
                  "point spare: line 7 is an output line that no output "
                  "targets"),
              std::string::npos)
        << compiled.errors;
    const IoCompiled input = compile_io(
        io_tree(SIM,
                "          - { name: spare, address: { line: 7, direction: "
                "input } }\n"));
    EXPECT_TRUE(input.status.ok()) << input.errors;
}

// A simulator channel on a helper thread runs with inputs alone; with an
// output it is not run until the helper's rules for one come (D-355, D-359).
TEST(IoDescribe, AHelperChannelWithAnOutputIsCompiledAndNotRun) {
    const std::string helper = std::string(SIM) + ", scan: helper";
    const IoCompiled inputs = compile_io(
        io_tree(helper,
                "          - { name: spare, address: { line: 7, direction: "
                "input } }\n"));
    ASSERT_TRUE(inputs.status.ok()) << inputs.errors;
    EXPECT_TRUE(inputs.config.channels.at(0).not_run.empty());
    const IoCompiled output = compile_io(lamp_tree("safe", helper));
    ASSERT_TRUE(output.status.ok()) << output.errors;
    EXPECT_NE(output.config.channels.at(0).not_run.find(
                  "outputs on a helper channel are not served"),
              std::string::npos);
    const IoCompiled scanned = compile_io(lamp_tree("safe", std::string(SIM)));
    ASSERT_TRUE(scanned.status.ok()) << scanned.errors;
    EXPECT_TRUE(scanned.config.channels.at(0).not_run.empty());
}

// The check and the run-time compile go by one rule (D-411): a tree that the
// check refuses for an output (CF-671, once, at its target line) has its
// channel not run at `scada-io`'s start, with the same reason, and a tree
// the check accepts has it run. The one case the check cannot know is
// `scan: auto` on a chip off the platform bus: accepted here, and refused at
// the open (`GpioUnserved.AnOutputOnAChipThatNeedsAHelperIsRefusedOnce`).
struct Served {
    std::string_view channel;
    bool in_gpio_build;  // served where the build has the gpio backend
    bool in_any_build;
};
class ServedOutputs : public ::testing::TestWithParam<Served> {};

TEST_P(ServedOutputs, TheCheckAndTheRunTimeCompileAgree) {
    const bool served =
        SCADA_IO_GPIO_V2 ? GetParam().in_gpio_build : GetParam().in_any_build;
    const std::string tree = lamp_tree("safe", std::string(GetParam().channel));
    const IoCompiled run = compile_io(tree);
    ASSERT_TRUE(run.status.ok()) << run.errors;
    const std::string& not_run = run.config.channels.at(0).not_run;
    EXPECT_EQ(not_run.empty(), served) << not_run;
    EXPECT_EQ(run.errors.find("CF-671"), std::string::npos) << run.errors;
    const IoCompiled checked = compile_io(tree, std::nullopt, true);
    EXPECT_EQ(checked.status.ok(), served) << checked.errors;
    const std::size_t first = checked.errors.find("CF-671");
    EXPECT_EQ(first == std::string::npos, served) << checked.errors;
    if (!served) {
        EXPECT_EQ(checked.errors.find("CF-671", first + 1), std::string::npos)
            << checked.errors;
        EXPECT_NE(
            checked.errors.find("channel c1: output lamp_cmd: " + not_run),
            std::string::npos)
            << checked.errors;
    }
}

INSTANTIATE_TEST_SUITE_P(
    Channels, ServedOutputs,
    ::testing::Values(
        Served{"backend: gpio, chip: board", true, false},
        Served{"backend: gpio, chip: board, scan: auto", true, false},
        Served{"backend: gpio, chip: board, scan: every_cycle", true, false},
        Served{"backend: gpio, chip: board, scan: helper", false, false},
        Served{"backend: simulator", true, true},
        Served{"backend: simulator, scan: every_cycle", true, true},
        Served{"backend: simulator, scan: helper", false, false}));

// CW-673 (D-411): each `gpio` output of an explicit `every_cycle` channel,
// in the check and at run time, beside the channel's CW-660. None for
// `auto`, for a channel of inputs, or on the simulator.
TEST(IoDescribe, AGpioOutputInAnEveryCycleChannelIsCw673) {
    const std::string every = "backend: gpio, chip: board, scan: every_cycle";
    for (const bool checking : {false, true}) {
        const IoCompiled warned =
            compile_io(lamp_tree("safe", every), std::nullopt, checking);
        const std::size_t first = warned.warnings.find("CW-673");
        ASSERT_NE(first, std::string::npos) << warned.warnings;
        EXPECT_EQ(warned.warnings.find("CW-673", first + 1), std::string::npos);
        EXPECT_NE(warned.warnings.find("channel c1: output lamp_cmd: on an "
                                       "I2C, SPI or USB chip a hung bus"),
                  std::string::npos)
            << warned.warnings;
        EXPECT_NE(warned.warnings.find("CW-660"), std::string::npos);
    }
    const std::string button =
        "          - { name: button, address: { line: 3, direction: input } "
        "}\n";
    for (const std::string& tree :
         {lamp_tree("safe", "backend: gpio, chip: board"),
          lamp_tree("safe", "backend: simulator, scan: every_cycle"),
          io_tree(every, button)}) {
        const IoCompiled quiet = compile_io(tree);
        ASSERT_TRUE(quiet.status.ok()) << quiet.errors;
        EXPECT_EQ(quiet.warnings.find("CW-673"), std::string::npos)
            << quiet.warnings;
    }
}

// A gpio channel with an output is compiled and run where the build has the
// backend (107-g3d-2, D-411); an iio channel is compiled and run (107-h1,
// D-403).
TEST(IoDescribe, GpioAndIioChannelsAreCompiled) {
    const IoCompiled gpio =
        compile_io(lamp_tree("safe", "backend: gpio, chip: board-gpio"));
    ASSERT_TRUE(gpio.status.ok()) << gpio.errors;
    EXPECT_EQ(channel_binding(gpio.config.channels.at(0))->chip, "board-gpio");
    EXPECT_EQ(gpio.config.channels.at(0).not_run.empty(),
              SCADA_IO_GPIO_V2 != 0);
    EXPECT_EQ(gpio.warnings.find("CW-664"), std::string::npos);
    const IoCompiled iio = compile_io(io_tree(
        "backend: iio, device: adc0",
        "          - { name: v, address: { channel: in_voltage0 } }\n"));
    ASSERT_TRUE(iio.status.ok()) << iio.errors;
    EXPECT_TRUE(iio.config.channels.at(0).not_run.empty());
    const PointBinding* voltage = point_binding(device_of(iio).points.at(0));
    ASSERT_NE(voltage, nullptr);
    EXPECT_FALSE(voltage->digital);
    EXPECT_EQ(voltage->analog_channel, "in_voltage0");
    EXPECT_EQ(device_of(iio).points.at(0).rules.raw_kind,
              driver::RawKind::FLOAT);
}

struct Refused {
    const char* name;
    const char* channel;
    const char* points;
    const char* code;
};

// gtest's printer for a case (found by its name), so that a failure names
// the case and its code instead of the struct's bytes.
// NOLINTNEXTLINE(readability-identifier-naming)
void PrintTo(const Refused& each, std::ostream* out) {
    *out << each.name << " (" << each.code << ")";
}

class IoDescribeRefuses : public ::testing::TestWithParam<Refused> {};

TEST_P(IoDescribeRefuses, WithItsCode) {
    const Refused& each = GetParam();
    const IoCompiled compiled = compile_io(io_tree(each.channel, each.points));
    EXPECT_FALSE(compiled.status.ok()) << each.name;
    EXPECT_NE(compiled.errors.find(each.code), std::string::npos)
        << each.name << "\n"
        << compiled.errors;
}

std::string name_of(const ::testing::TestParamInfo<Refused>& each) {
    return each.param.name;
}

INSTANTIATE_TEST_SUITE_P(
    Keys, IoDescribeRefuses,
    ::testing::Values(
        Refused{"gpio_without_chip", "backend: gpio",
                "          - { name: a, address: { line: 1, direction: "
                "input } }\n",
                "CF-642"},
        Refused{"chip_on_a_simulator", "backend: simulator, chip: x",
                "          - { name: a, address: { line: 1, direction: "
                "input } }\n",
                "CF-641"},
        Refused{"iio_without_device", "backend: iio",
                "          - { name: a, address: { channel: in0 } }\n",
                "CF-642"},
        Refused{"line_beyond_1023", SIM,
                "          - { name: a, address: { line: 1024, direction: "
                "input } }\n",
                "CF-641"},
        Refused{"no_direction_on_a_line", SIM,
                "          - { name: a, address: { line: 1 } }\n", "CF-642"},
        Refused{"channel_on_gpio", "backend: gpio, chip: x",
                "          - { name: a, address: { channel: in0 } }\n",
                "CF-641"},
        Refused{"line_on_iio", "backend: iio, device: adc0",
                "          - { name: a, address: { line: 1, direction: "
                "input } }\n",
                "CF-641"},
        Refused{"line_and_channel", SIM,
                "          - { name: a, address: { line: 1, channel: in0, "
                "direction: input } }\n",
                "CF-641"},
        Refused{"debounce_over_1s", SIM,
                "          - { name: a, address: { line: 1, direction: "
                "input, debounce: 2s } }\n",
                "CF-641"},
        Refused{"filter_on_a_line", SIM,
                "          - { name: a, address: { line: 1, direction: "
                "input, filter: 1s } }\n",
                "CF-641"},
        Refused{"at_start_on_an_input", SIM,
                "          - { name: a, address: { line: 1, direction: "
                "input, at_start: hold } }\n",
                "CF-641"},
        Refused{"analog_output", SIM,
                "          - { name: a, address: { channel: in0, direction: "
                "output } }\n",
                "CF-641"}),
    name_of);

// CF-665 (B.3): each rule of a profile.
INSTANTIATE_TEST_SUITE_P(
    Profiles, IoDescribeRefuses,
    ::testing::Values(
        Refused{"profile_without_type", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "max: 1, period: 1s } } }\n",
                "CF-665"},
        Refused{"profile_of_unknown_type", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: zigzag } } }\n",
                "CF-665"},
        Refused{"key_the_type_does_not_take", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: constant, period: 1s } } }\n",
                "CF-665"},
        Refused{"ramp_without_max", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: ramp, period: 1s } } }\n",
                "CF-665"},
        Refused{"ramp_without_period", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: ramp, max: 1 } } }\n",
                "CF-665"},
        Refused{"min_not_below_max", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: sine, min: 2, max: 2, period: 1s } } }\n",
                "CF-665"},
        Refused{"max_infinite", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: ramp, max: .inf, period: 1s } } }\n",
                "CF-665"},
        Refused{"value_not_a_number", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: constant, value: .nan } } }\n",
                "CF-665"},
        Refused{"period_below_10ms", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: ramp, max: 1, period: 5ms } } }\n",
                "CF-665"},
        Refused{"phase_beyond_the_period", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: sine, max: 1, period: 1s, phase: 2s } } }\n",
                "CF-665"},
        Refused{"duty_of_0", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: square, period: 1s, duty: 0 } } }\n",
                "CF-665"},
        Refused{"profile_not_a_map", SIM,
                "          - { name: a, address: { channel: in0, profile: "
                "ramp } }\n",
                "CF-665"},
        Refused{"duty_of_1", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: square, period: 1s, duty: 1 } } }\n",
                "CF-665"},
        Refused{"seed_beyond_32_bits", SIM,
                "          - { name: a, address: { channel: in0, profile: { "
                "type: random, max: 1, period: 1s, seed: 4294967296 } } }\n",
                "CF-665"},
        Refused{"digital_constant_of_2", SIM,
                "          - { name: a, address: { line: 1, direction: input, "
                "profile: { type: constant, value: 2 } } }\n",
                "CF-665"},
        Refused{"digital_ramp", SIM,
                "          - { name: a, address: { line: 1, direction: input, "
                "profile: { type: ramp, max: 1, period: 1s } } }\n",
                "CF-665"},
        Refused{"digital_square_of_0_to_2", SIM,
                "          - { name: a, address: { line: 1, direction: input, "
                "profile: { type: square, max: 2, period: 1s } } }\n",
                "CF-665"},
        Refused{"profile_on_gpio", "backend: gpio, chip: x",
                "          - { name: a, address: { line: 1, direction: input, "
                "profile: { type: constant } } }\n",
                "CF-665"}),
    name_of);

TEST(IoDescribe, AProfileOnAnOutputGivesCf665) {
    const IoCompiled compiled = compile_io(io_tree(
        SIM,
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: safe, profile: { type: "
        "constant } } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(compiled.errors.find("CF-665"), std::string::npos)
        << compiled.errors;
}

// `invert: true` on a scada-io line is refused, output or input (CF-672,
// #664, D-363 amended): a line's inversion is `active_low`, which the
// kernel applies to writes, `at_start` and the stop step too. A frame
// protocol keeps its `invert` (EncodeWrite.APlainInvertedPulseIsNoEncoding).
TEST(IoDescribe, AnInvertedLineIsCf672) {
    const IoCompiled output = compile_io(io_tree(
        SIM,
        "          - { name: lamp, access: rw, storage: volatile, invert: "
        "true, address: { line: 5, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    EXPECT_FALSE(output.status.ok());
    EXPECT_NE(output.errors.find("CF-672"), std::string::npos) << output.errors;
    EXPECT_NE(output.errors.find("lamp: invert is not used on scada-io "
                                 "lines; use active_low"),
              std::string::npos)
        << output.errors;
    const IoCompiled input = compile_io(
        io_tree(SIM,
                "          - { name: button, invert: true, address: { line: 3, "
                "direction: input } }\n"));
    EXPECT_FALSE(input.status.ok());
    EXPECT_NE(input.errors.find("CF-672"), std::string::npos) << input.errors;
    EXPECT_NE(input.errors.find("button: invert is not used"),
              std::string::npos)
        << input.errors;
}

// A bit's `invert` (CS 5.4) is the same second inversion on the bit's tag,
// so it is CF-672 too, at the bit's key (the C++ review of PR 665). A bit
// given by its name alone, or with `invert: false`, is accepted. Whether
// `bits` belong on a scada-io point at all is another question.
TEST(IoDescribe, AnInvertedBitIsCf672) {
    const IoCompiled inverted = compile_io(
        io_tree(SIM,
                "          - { name: button, bits: { 0: { name: b0, invert: "
                "true }, 1: b1 }, address: { line: 3, direction: input } }\n"));
    EXPECT_FALSE(inverted.status.ok());
    EXPECT_NE(inverted.errors.find("CF-672"), std::string::npos)
        << inverted.errors;
    EXPECT_NE(inverted.errors.find("b0: invert is not used on scada-io lines"),
              std::string::npos)
        << inverted.errors;
    const IoCompiled plain = compile_io(io_tree(
        SIM,
        "          - { name: button, bits: { 0: { name: b0, invert: "
        "false }, 1: b1 }, address: { line: 3, direction: input } }\n"));
    EXPECT_EQ(plain.errors.find("CF-672"), std::string::npos) << plain.errors;
}

// And on an analog point, simulator or iio: the rule is every io point's.
TEST(IoDescribe, AnInvertedAnalogPointIsCf672) {
    for (const char* channel : {SIM, "backend: iio, device: adc0"}) {
        const IoCompiled compiled = compile_io(
            io_tree(channel,
                    "          - { name: level, invert: true, address: { "
                    "channel: in_voltage0 } }\n"));
        EXPECT_FALSE(compiled.status.ok()) << channel;
        EXPECT_NE(compiled.errors.find("level: invert is not used"),
                  std::string::npos)
            << channel << "\n"
            << compiled.errors;
    }
}

// `active_low` is the line's inversion, and `invert: false` changes nothing:
// both are accepted (#664).
TEST(IoDescribe, ActiveLowAndInvertFalseAreAccepted) {
    const IoCompiled active_low = compile_io(io_tree(
        SIM,
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 5, direction: output, at_start: safe, active_low: true } }\n"
        "          - { name: button, address: { line: 3, direction: input, "
        "active_low: true } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    EXPECT_TRUE(active_low.status.ok()) << active_low.errors;
    const IoCompiled not_inverted = compile_io(io_tree(
        SIM,
        "          - { name: button, invert: false, address: { line: 3, "
        "direction: input } }\n"));
    EXPECT_TRUE(not_inverted.status.ok()) << not_inverted.errors;
    EXPECT_EQ(not_inverted.errors.find("CF-672"), std::string::npos)
        << not_inverted.errors;
}

// Every profile B.3 allows is accepted, its keys compiled.
TEST(IoDescribe, EveryProfileB3AllowsIsCompiled) {
    const IoCompiled compiled = compile_io(io_tree(
        SIM,
        "          - { name: c, address: { channel: c, profile: { type: "
        "constant, value: -2.5 } } }\n"
        "          - { name: r, address: { channel: r, profile: { type: ramp, "
        "min: -1, max: 1, period: 10ms } } }\n"
        "          - { name: s, address: { channel: s, profile: { type: sine, "
        "max: 10, period: 1h, phase: 1h } } }\n"
        "          - { name: q, address: { channel: q, profile: { type: "
        "square, min: 0, max: 5, period: 2s, duty: 0.25 } } }\n"
        "          - { name: x, address: { channel: x, profile: { type: "
        "random, max: 1, period: 1s, seed: 4294967295 } } }\n"
        "          - { name: d, address: { line: 1, direction: input, "
        "profile: { type: square, period: 1s } } }\n"
        "          - { name: e, address: { line: 2, direction: input, "
        "profile: { type: constant, value: 1 } } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledDevice& device = device_of(compiled);
    const Profile& constant = point_binding(device.points.at(0))->profile;
    EXPECT_EQ(constant.type, ProfileType::CONSTANT);
    EXPECT_EQ(constant.value, -2.5);
    const Profile& sine = point_binding(device.points.at(2))->profile;
    EXPECT_EQ(sine.type, ProfileType::SINE);
    EXPECT_EQ(sine.period_ns, 3'600'000'000'000);
    EXPECT_EQ(sine.phase_ns, 3'600'000'000'000);
    const Profile& square = point_binding(device.points.at(3))->profile;
    EXPECT_EQ(square.duty, 0.25);
    EXPECT_EQ(square.max, 5);
    EXPECT_EQ(point_binding(device.points.at(4))->profile.seed, 4294967295U);
    const Profile& digital = point_binding(device.points.at(5))->profile;
    EXPECT_EQ(digital.min, 0);
    EXPECT_EQ(digital.max, 1);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
