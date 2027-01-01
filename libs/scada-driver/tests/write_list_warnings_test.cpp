// The framework's CW-642 (driver interface contract 6.6, 17.1; #136 C-10,
// D-385): a list of n writes holds its unit and the unit's siblings for
// (n - 1) write intervals with no poll or keep-alive, which is warned of
// when it exceeds the unit's shortest poll period, or its devices'
// `idle_timeout` or `keepalive`, whichever is shortest.

#include "write_list_warnings.h"

#include "compile_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "test_protocol.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
constexpr std::int64_t MILLISECOND = 1'000'000;
constexpr std::int64_t SECOND = 1'000'000'000;

// A device on `unit` that reads in the poll groups `groups` of the
// channel's `group_count`, with one setpoint output per entry of `lists`,
// each sending a list of that many writes.
CompiledDevice device_with(std::string name, std::uint32_t unit,
                           const std::vector<std::size_t>& groups,
                           const std::vector<std::uint8_t>& lists,
                           std::size_t group_count = 2) {
    CompiledDevice device;
    device.name = std::move(name);
    device.unit = unit;
    device.pacing.min_write_interval_ns = 0;
    device.plan.by_group.assign(group_count, {});
    for (const std::size_t group : groups) {
        device.plan.requests.push_back(Request{});
        device.plan.by_group.at(group).push_back(
            static_cast<std::uint32_t>(device.plan.requests.size() - 1));
    }
    for (std::size_t index = 0; index < lists.size(); ++index) {
        CompiledOutput output;
        output.name = device.name + ".o" + std::to_string(index + 1);
        output.value.size = lists[index];
        device.outputs.push_back(std::move(output));
    }
    return device;
}

// A channel with the groups `fast` (1 s) and `slow` (10 s), its write
// interval `interval_ns`.
CompiledChannel channel_with(std::int64_t interval_ns) {
    CompiledChannel channel;
    channel.name = "c1";
    channel.pacing.min_write_interval_ns = interval_ns;
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "fast", .period_ns = SECOND});
    channel.poll_groups.push_back(
        CompiledPollGroup{.name = "slow", .period_ns = 10 * SECOND});
    return channel;
}

constexpr std::size_t FAST = 0;
constexpr std::size_t SLOW = 1;

// The warnings `channel` gives, each output at a place of its own: line
// 10 * (device + 1) + output, column 5.
std::vector<conf::Diagnostic> warnings_of(const CompiledChannel& channel) {
    std::vector<std::vector<std::optional<conf::Diagnostic>>> places(
        channel.devices.size());
    for (std::size_t device = 0; device < places.size(); ++device) {
        for (std::size_t output = 0;
             output < channel.devices[device].outputs.size(); ++output) {
            conf::Diagnostic place;
            place.location.file = "drivers/modbus/c1.yaml";
            place.location.line =
                static_cast<std::uint32_t>((10 * (device + 1)) + output);
            place.location.column = 5;
            places[device].emplace_back(std::move(place));
        }
    }
    conf::Diagnostics out;
    warn_long_write_lists(channel, places, out);
    conf::Report report;
    out.move_into(report);
    EXPECT_EQ(report.error_count, 0U);
    return report.warnings;
}

std::vector<std::string> formatted(
    const std::vector<conf::Diagnostic>& warnings) {
    std::vector<std::string> lines;
    lines.reserve(warnings.size());
    for (const conf::Diagnostic& warning : warnings) {
        lines.push_back(conf::format(warning));
    }
    return lines;
}

TEST(WriteListWarnings, AListHeldExactlyItsShortestPollPeriodIsNotWarned) {
    // Three writes 500 ms apart hold unit 1 for 1 s, the period of `fast`.
    CompiledChannel channel = channel_with(500 * MILLISECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3}));
    const std::vector<UnitHold> holds = unit_holds(channel);
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].held_ns, SECOND);
    EXPECT_EQ(holds[0].poll_ns, SECOND);
    EXPECT_TRUE(warnings_of(channel).empty());
}

TEST(WriteListWarnings, OneIntervalMoreThanThePollPeriodIsCw642) {
    CompiledChannel channel = channel_with(500 * MILLISECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {4}));
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:10:5: warning CW-642: output "
                  "d1.o1: its write list holds unit 1 for 1500ms, longer "
                  "than its shortest poll period 1s"});
}

TEST(WriteListWarnings, ASiblingsShorterPeriodDecides) {
    // d1 reads only `slow` (10 s); its three writes 1 s apart hold the unit
    // for 2 s. d2 on the same unit reads `fast` (1 s), so the unit is held
    // past a period of d2's.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {SLOW}, {3}));
    channel.devices.push_back(device_with("d2", 1, {FAST}, {}));
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:10:5: warning CW-642: output "
                  "d1.o1: its write list holds unit 1 for 2s, longer than "
                  "its shortest poll period 1s"});
    // On a unit of its own, d2 is not held.
    channel.devices[1].unit = 2;
    EXPECT_TRUE(warnings_of(channel).empty());
}

TEST(WriteListWarnings, ADeviceReadingSeveralGroupsTakesTheShortestPeriod) {
    // d1 reads `fast` (1 s) and `slow` (10 s): its 2 s hold exceeds 1 s.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST, SLOW}, {3}));
    const std::vector<UnitHold> holds = unit_holds(channel);
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].poll_ns, SECOND);
    EXPECT_EQ(warnings_of(channel).size(), 1U);
}

TEST(WriteListWarnings, TheUnitsLargestWriteIntervalCounts) {
    // The channel's 100 ms, d2's 600 ms: the scheduler keeps 600 ms between
    // two writes of the unit (6.4), so three writes hold it for 1200 ms.
    CompiledChannel channel = channel_with(100 * MILLISECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3}));
    channel.devices.push_back(device_with("d2", 1, {}, {}));
    channel.devices[1].pacing.min_write_interval_ns = 600 * MILLISECOND;
    const std::vector<UnitHold> holds = unit_holds(channel);
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].held_ns, 1200 * MILLISECOND);
    EXPECT_EQ(warnings_of(channel).size(), 1U);
    // The channel's interval alone, when larger.
    channel.devices[1].pacing.min_write_interval_ns = 0;
    channel.pacing.min_write_interval_ns = 600 * MILLISECOND;
    EXPECT_EQ(unit_holds(channel).at(0).held_ns, 1200 * MILLISECOND);
}

TEST(WriteListWarnings, ADisabledSiblingsIntervalCounts) {
    // The scheduler paces a unit by every device of it, a disabled one
    // included: d2's 1 s raises the hold of d1's three writes to 2 s, past
    // `fast` (D-385; the C++ review of PR 620).
    CompiledChannel channel = channel_with(0);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3}));
    channel.devices.push_back(device_with("d2", 1, {}, {}));
    channel.devices[1].enabled = false;
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[1].pacing.min_write_interval_ns = SECOND;
    EXPECT_EQ(unit_holds(channel).at(0).held_ns, 2 * SECOND);
    EXPECT_EQ(warnings_of(channel).size(), 1U);
}

TEST(WriteListWarnings, DevicesOfTheirOwnUnitsStayApart) {
    // d1's three writes 1 s apart and only `slow`; d2 reads `fast` and has
    // no outputs. Each a unit of its own, d1 is not warned of; were they
    // one unit, `fast` would be held past its period.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(
        device_with("d1", CompiledDevice::OWN_UNIT, {SLOW}, {3}));
    channel.devices.push_back(
        device_with("d2", CompiledDevice::OWN_UNIT, {FAST}, {}));
    EXPECT_TRUE(warnings_of(channel).empty());
    // The same two on one unit id are warned of.
    channel.devices[0].unit = 7;
    channel.devices[1].unit = 7;
    EXPECT_EQ(warnings_of(channel).size(), 1U);
}

TEST(WriteListWarnings, IdleTimeoutIsALimitAtItsThreshold) {
    // No poll group: only `idle_timeout` limits. Three writes 1 s apart
    // hold the unit for 2 s.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {}, {3}));
    channel.devices[0].idle_timeout_ns = 2 * SECOND;
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[0].idle_timeout_ns = 2 * SECOND - MILLISECOND;
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:10:5: warning CW-642: output "
                  "d1.o1: its write list holds unit 1 for 2s, longer than "
                  "idle_timeout 1999ms"});
}

TEST(WriteListWarnings, AKeepaliveShorterThanIdleTimeoutDecides) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {SLOW}, {3}));
    channel.devices[0].idle_timeout_ns = 5 * SECOND;
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[0].keepalive_ns = SECOND;
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:10:5: warning CW-642: output "
                  "d1.o1: its write list holds unit 1 for 2s, longer than "
                  "keepalive 1s"});
    // A keep-alive alone is a limit too, at its threshold.
    channel.devices[0].idle_timeout_ns = 0;
    channel.devices[0].keepalive_ns = 2 * SECOND;
    EXPECT_TRUE(warnings_of(channel).empty());
}

TEST(WriteListWarnings, OnceAUnitAtTheOutputWithTheLongestList) {
    // d1's lists of 2 and 4 writes, d2's of 3, all on unit 1: one warning,
    // at d1's second output.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {2, 4}));
    channel.devices.push_back(device_with("d2", 1, {FAST}, {3}));
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:11:5: warning CW-642: output "
                  "d1.o2: its write list holds unit 1 for 3s, longer than "
                  "its shortest poll period 1s"});
    // Each unit is warned of on its own.
    channel.devices[1].unit = 2;
    EXPECT_EQ(warnings_of(channel).size(), 2U);
}

TEST(WriteListWarnings, OnATieTheFirstOutputInTheFileIsNamed) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3, 3}));
    channel.devices.push_back(device_with("d2", 1, {FAST}, {3}));
    const std::vector<UnitHold> holds = unit_holds(channel);
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].device, 0U);
    EXPECT_EQ(holds[0].output, 0U);
}

TEST(WriteListWarnings, TheLongestOfAnOutputsListsCounts) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {1}));
    channel.devices[0].outputs[0].on.size = 3;
    const std::vector<UnitHold> holds = unit_holds(channel);
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].writes, 3U);
    channel.devices[0].outputs[0].on.size = 0;
    channel.devices[0].outputs[0].off.size = 3;
    EXPECT_EQ(unit_holds(channel).at(0).writes, 3U);
}

TEST(WriteListWarnings, ADeviceOfItsOwnUnitIsNamed) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(
        device_with("d1", CompiledDevice::OWN_UNIT, {FAST}, {3}));
    EXPECT_EQ(formatted(warnings_of(channel)),
              std::vector<std::string>{
                  "drivers/modbus/c1.yaml:10:5: warning CW-642: output "
                  "d1.o1: its write list holds device d1 for 2s, longer "
                  "than its shortest poll period 1s"});
    // Two devices of their own units are two units.
    channel.devices.push_back(
        device_with("d2", CompiledDevice::OWN_UNIT, {}, {}));
    EXPECT_EQ(unit_holds(channel).size(), 1U);
}

TEST(WriteListWarnings, NothingIsWarnedWithoutALimitOrAList) {
    // No poll group read, no `idle_timeout`, no `keepalive`.
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {}, {4}));
    EXPECT_TRUE(warnings_of(channel).empty());
    // Single writes hold nothing; no outputs, no hold.
    channel.devices[0] = device_with("d1", 1, {FAST}, {1});
    EXPECT_EQ(unit_holds(channel).at(0).held_ns, 0);
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[0] = device_with("d1", 1, {FAST}, {});
    EXPECT_TRUE(unit_holds(channel).empty());
}

TEST(WriteListWarnings, DisabledOrLocalOutputsAreNotCounted) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3}));
    channel.devices[0].enabled = false;
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[0].enabled = true;
    channel.devices[0].outputs[0].local = true;
    EXPECT_TRUE(warnings_of(channel).empty());
    channel.devices[0].outputs[0].local = false;
    channel.enabled = false;
    EXPECT_TRUE(warnings_of(channel).empty());
    // A disabled sibling's shorter period does not count either.
    channel.enabled = true;
    channel.devices[0] = device_with("d1", 1, {SLOW}, {3});
    channel.devices.push_back(device_with("d2", 1, {FAST}, {}));
    channel.devices[1].enabled = false;
    EXPECT_TRUE(warnings_of(channel).empty());
}

TEST(WriteListWarnings, AnOutputWithoutAPlaceIsSkipped) {
    CompiledChannel channel = channel_with(SECOND);
    channel.devices.push_back(device_with("d1", 1, {FAST}, {3}));
    std::vector<std::vector<std::optional<conf::Diagnostic>>> places(1);
    places[0].emplace_back(std::nullopt);
    conf::Diagnostics out;
    warn_long_write_lists(channel, places, out);
    conf::Report report;
    out.move_into(report);
    EXPECT_TRUE(report.warnings.empty());
}

// Through the framework's compile, as the check mode runs it (stage 7):
// the test protocol's `write: { steps: 3 }` and a 1 s write interval hold
// unit 1 for 2 s, past `fast`'s 1 s.
TEST(WriteListWarnings, TheCompileGivesCw642AtTheOutput) {
    const std::string yaml =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, poll_groups: { fast: { period: "
        "1s, priority: 1 } } }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        unit_id: 1\n"
        "        min_write_interval: 1s\n"
        "        idle_timeout: 30s\n"
        "        points:\n"
        "          - { name: sp, access: rw, storage: volatile, poll_group: "
        "fast, address: { table: holding, register: 2, type: int16, write: "
        "{ steps: 3 } } }\n"
        "outputs:\n"
        "  - { name: o1, area: a, safe_state: hold, kind: setpoint, target: "
        "d1.sp, no_feedback: true }\n";
    const std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file.has_value()) {
        GTEST_FAIL() << "no fixture";
    }
    conf::Diagnostics errors;
    CompiledConfig config;
    const Status status = compile_config(CompileSource{.file = &*file},
                                         test::TestProtocol(), config, errors);
    conf::Report report;
    errors.move_into(report);
    ASSERT_TRUE(status.ok()) << status.message();
    EXPECT_EQ(config.channels.at(0).devices.at(0).idle_timeout_ns, 30 * SECOND);
    std::vector<std::string> lines;
    for (const conf::Diagnostic& warning : report.warnings) {
        if (warning.code == FRAMEWORK_WARNING_WRITE_LIST) {
            lines.push_back(conf::format(warning));
        }
    }
    ASSERT_EQ(lines.size(), 1U)
        << ::testing::PrintToString(formatted(report.warnings));
    EXPECT_NE(lines[0].find("warning CW-642: output o1: its write list holds "
                            "unit 1 for 2s, longer than its shortest poll "
                            "period 1s"),
              std::string::npos)
        << lines[0];
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::driver::detail
