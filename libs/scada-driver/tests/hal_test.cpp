// The HAL interface (driver interface contract 13.5; #287, D-251): the
// compile with a HAL's binding keys, and the test HAL that later slices
// run the scan on.

#include "scada/driver/hal.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/raw_value.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace scada::driver::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

const TestHalPoint* binding(const CompiledConfig& config, std::size_t point) {
    return dynamic_cast<const TestHalPoint*>(
        config.channels.at(0).devices.at(0).points.at(point).protocol.get());
}

// The one predicate for the outputs served (D-411): each condition false in
// turn.
TEST(HalCompile, OutputsAreServedOnARunChannelsEnabledDevicesOnly) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, io_tree("safe"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    CompiledChannel& channel = compiled.config.channels.at(0);
    EXPECT_TRUE(serves_outputs(channel));
    channel.enabled = false;
    EXPECT_FALSE(serves_outputs(channel));
    channel.enabled = true;
    channel.not_run = "not in this build";
    EXPECT_FALSE(serves_outputs(channel));
    channel.not_run.clear();
    channel.devices.at(0).enabled = false;
    EXPECT_FALSE(serves_outputs(channel));
    channel.devices.at(0).enabled = true;
    channel.devices.at(0).outputs.clear();
    EXPECT_FALSE(serves_outputs(channel));
}

TEST(HalCompile, TheLineBindingAndAtStartAreCompiled) {
    TestLines lines;
    const TestHal hal(lines);
    const HalCompiled compiled = compile_with(hal, io_tree("safe"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const TestHalPoint* button = binding(compiled.config, 0);
    const TestHalPoint* lamp = binding(compiled.config, 1);
    ASSERT_NE(button, nullptr);
    ASSERT_NE(lamp, nullptr);
    EXPECT_EQ(button->line, 3U);
    EXPECT_FALSE(button->output);
    EXPECT_EQ(lamp->line, 5U);
    EXPECT_TRUE(lamp->output);
    const CompiledDevice& device = compiled.config.channels.at(0).devices.at(0);
    ASSERT_EQ(device.outputs.size(), 1U);
    // The HAL's `at_start` survives the framework's compile of the
    // output's fail-safe keys, which comes after it.
    EXPECT_EQ(device.outputs[0].fail_safe.at_start, AtStart::SAFE);
    // Only the compile with a HAL makes an output local (D-272).
    EXPECT_TRUE(device.outputs[0].local);
    ASSERT_TRUE(device.outputs[0].fail_safe.safe.has_value());
    EXPECT_EQ(device.outputs[0].fail_safe.safe.value_or(OrderChoice{}).list,
              OrderList::OFF);
    // The scan reads every input point each cycle: nothing is planned.
    EXPECT_TRUE(device.plan.requests.empty());
}

TEST(HalCompile, AtStartHoldIsCompiled) {
    TestLines lines;
    const TestHal hal(lines);
    const HalCompiled compiled = compile_with(hal, io_tree("hold"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    EXPECT_EQ(compiled.config.channels.at(0)
                  .devices.at(0)
                  .outputs.at(0)
                  .fail_safe.at_start,
              AtStart::HOLD);
}

// A binding the HAL refuses refuses the file, at its place.
TEST(HalCompile, AnOutputWithoutAtStartIsRefused) {
    TestLines lines;
    const TestHal hal(lines);
    const HalCompiled compiled = compile_with(hal, io_tree(""));
    EXPECT_EQ(compiled.status.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(compiled.errors.find("at_start"), std::string::npos)
        << compiled.errors;
}

// A backend that compiles no `at_start` for a local output, and refuses
// nothing, does not leave the line at no defined start level: the
// framework refuses the output at its place (13.5, CF-642).
TEST(HalCompile, TheFrameworkRefusesAnOutputTheBackendLeftWithoutAtStart) {
    TestLines lines;
    lines.forgets_at_start = true;
    const TestHal hal(lines);
    const HalCompiled compiled = compile_with(hal, io_tree("safe"));
    EXPECT_EQ(compiled.status.code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(compiled.errors.find("CF-642"), std::string::npos)
        << compiled.errors;
    EXPECT_NE(compiled.errors.find("lamp_cmd"), std::string::npos)
        << compiled.errors;
    EXPECT_NE(compiled.errors.find("at_start"), std::string::npos)
        << compiled.errors;
}

// A HAL output that writes through its value list reaches the
// framework's write-shape check (8.4) like a protocol's, and a whole
// digital line takes it.
TEST(HalCompile, AValueListOutputPassesTheWriteShapeCheck) {
    TestLines lines;
    lines.value_list_only = true;
    const TestHal hal(lines);
    const HalCompiled compiled = compile_with(hal, io_tree("hold"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const CompiledOutput& output =
        compiled.config.channels.at(0).devices.at(0).outputs.at(0);
    EXPECT_TRUE(sends_value_list(output));
    EXPECT_EQ(output.value.size, 1U);
    EXPECT_EQ(output.raw_width, 1U);
}

// `control_attach_grace` of the file reaches the compiled configuration
// (8.13.2 rule 3), for a HAL's compile as for a protocol's.
TEST(HalCompile, TheControlAttachGraceIsCompiled) {
    TestLines lines;
    const TestHal hal(lines);
    std::optional<conf::ExpandedConfig> file = expanded_of(io_tree("hold"));
    if (!file) {
        FAIL();
    }
    constexpr std::int64_t GRACE_NS = 7'000'000'000;
    file->process_settings.control_attach_grace_ns = GRACE_NS;
    conf::Diagnostics errors;
    CompiledConfig config;
    ASSERT_TRUE(
        compile_config(CompileSource{.file = &*file}, hal, config, errors)
            .ok());
    EXPECT_EQ(config.control_attach_grace_ns, GRACE_NS);
}

// A frame protocol's compile of a remote output leaves `at_start` unset.
TEST(HalCompile, ARemoteOutputHasNoAtStart) {
    const Compiled compiled = compile_yaml(
        one_device("          - { name: run, access: rw, storage: volatile, "
                   "address: { table: coil, register: 1 } }\n") +
        "outputs:\n"
        "  - { name: run_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.run, no_feedback: true }\n");
    ASSERT_TRUE(compiled.status.ok()) << joined(compiled.errors);
    EXPECT_EQ(compiled.config.channels.at(0)
                  .devices.at(0)
                  .outputs.at(0)
                  .fail_safe.at_start,
              AtStart::NOT_COMPILED);
    EXPECT_FALSE(
        compiled.config.channels.at(0).devices.at(0).outputs.at(0).local);
}

// The test HAL itself, as the scan will use it.
class TestHalChannelTest : public ::testing::Test {
protected:
    void compile(const std::string& at_start) {
        compile_tree(io_tree(at_start));
    }
    void compile_tree(const std::string& tree) {
        HalCompiled compiled = compile_with(hal_, tree);
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
    }
    // The one channel compiled.
    [[nodiscard]] const CompiledChannel& channel() const {
        return config_.channels.at(0);
    }
    // The lines behind the HAL, which a test sets and reads.
    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] const TestHal& hal() const { return hal_; }
    // The channel's open state, set by open_channel.
    [[nodiscard]] std::unique_ptr<HalChannelState>& state() { return state_; }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
};

TEST_F(TestHalChannelTest, SafeAtStartRequestsTheLineAtItsSafeState) {
    compile("safe");
    lines().lines[5].level = true;
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    EXPECT_TRUE(lines().lines[5].requested);
    EXPECT_TRUE(lines().lines[5].output);
    EXPECT_FALSE(lines().lines[5].level);  // `safe_state: off`
    hal().close_channel(channel(), *state());
    EXPECT_FALSE(lines().lines[5].requested);
}

// io_tree(`hold`) with `scan` in its channel's map.
std::string with_scan(std::string_view scan) {
    std::string tree = io_tree("hold");
    constexpr std::string_view MAP = "type: tcp }";
    tree.replace(tree.find(MAP), MAP.size(),
                 "type: tcp, scan: " + std::string(scan) + " }");
    return tree;
}

// D-421: an explicit `scan: every_cycle` is the scan thread with reason
// SCAN_EXPLICIT, whatever the test set for the others, and keeps the call
// bound; without it, placement is the test's.
TEST_F(TestHalChannelTest, AnExplicitEveryCycleIsTheScanThread) {
    lines().placement.helper = true;
    lines().placement.reason = PlacementReason::HELPER_EXPLICIT;
    lines().placement.call_bound_ns = 2 * TEST_CALL_BOUND_NS;
    compile_tree(with_scan("every_cycle"));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    const HalPlacement placed = hal().placement(channel(), *state());
    EXPECT_FALSE(placed.helper);
    EXPECT_EQ(placed.reason, PlacementReason::SCAN_EXPLICIT);
    EXPECT_EQ(placed.call_bound_ns, 2 * TEST_CALL_BOUND_NS);
}

TEST_F(TestHalChannelTest, AnAutoScanIsThePlacementTheTestSet) {
    lines().placement.helper = true;
    lines().placement.reason = PlacementReason::HELPER_EXPLICIT;
    compile_tree(with_scan("auto"));
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    const HalPlacement placed = hal().placement(channel(), *state());
    EXPECT_TRUE(placed.helper);
    EXPECT_EQ(placed.reason, PlacementReason::HELPER_EXPLICIT);
}

TEST_F(TestHalChannelTest, AnotherScanIsRefused) {
    const HalCompiled compiled = compile_with(hal(), with_scan("helper"));
    EXPECT_FALSE(compiled.status.ok());
    EXPECT_NE(compiled.errors.find("scan is auto or every_cycle"),
              std::string::npos)
        << compiled.errors;
}

TEST_F(TestHalChannelTest, HoldAtStartKeepsTheLevelFound) {
    compile("hold");
    lines().lines[5].level = true;
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    EXPECT_TRUE(lines().lines[5].level);
}

TEST_F(TestHalChannelTest, ReadsInputsAndWritesOutputs) {
    compile("hold");
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    lines().lines[3].level = true;
    std::array<DeliveredSample, 4> storage{};
    SampleSink sink(storage);
    ASSERT_EQ(hal().read_inputs(channel(), *state(), sink), HalStatus::OK);
    ASSERT_EQ(sink.samples().size(), 1U);
    EXPECT_EQ(sink.samples()[0].point, 0U);
    EXPECT_EQ(sink.samples()[0].sample.outcome, Outcome::VALUE);
    EXPECT_EQ(sink.samples()[0].sample.raw.pattern, 1U);

    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 1, .value = raw_bool(true)}};
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(hal().write_outputs(channel(), *state(), writes, results),
              HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_TRUE(lines().lines[5].level);
    EXPECT_EQ(lines().lines[5].writes, 1U);

    const std::array<HalWrite, 1> safe{
        HalWrite{.point = 1, .value = raw_bool(false)}};
    ASSERT_EQ(hal().set_safe_state(channel(), *state(), safe, results),
              HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_FALSE(lines().lines[5].level);
    EXPECT_EQ(lines().lines[5].safe_writes, 1U);
}

// Two devices on one channel: a sample and a write name a point by its
// index within the channel (13.5), so each reaches its own line.
TEST(TestHalTwoDevices, EachPointReachesItsOwnLine) {
    TestLines lines;
    const TestHal hal(lines);
    const std::string yaml =
        one_device(
            "          - { name: button, address: { line: 3, "
            "direction: input } }\n"
            "          - { name: lamp, access: rw, storage: volatile, "
            "address: { line: 5, direction: output, at_start: hold } "
            "}\n") +
        "      - name: d2\n"
        "        unit_id: 2\n"
        "        points:\n"
        "          - { name: sensor, address: { line: 7, direction: input } "
        "}\n"
        "          - { name: valve, access: rw, storage: volatile, address: "
        "{ line: 9, direction: output, at_start: hold } }\n"
        "outputs:\n"
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: valve_cmd, area: a, safe_state: off, kind: single, "
        "target: d2.valve, no_feedback: true }\n";
    const HalCompiled compiled = compile_with(hal, yaml);
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const CompiledChannel& channel = compiled.config.channels.at(0);
    ASSERT_EQ(channel.devices.size(), 2U);
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, OpenKind::START, state), HalStatus::OK);

    lines.lines[7].level = true;
    std::array<DeliveredSample, 4> storage{};
    SampleSink sink(storage);
    ASSERT_EQ(hal.read_inputs(channel, *state, sink), HalStatus::OK);
    ASSERT_EQ(sink.samples().size(), 2U);
    EXPECT_EQ(sink.samples()[0].point, 0U);  // d1.button, line 3
    EXPECT_EQ(sink.samples()[0].sample.raw.pattern, 0U);
    EXPECT_EQ(sink.samples()[1].point, 2U);  // d2.sensor, line 7
    EXPECT_EQ(sink.samples()[1].sample.raw.pattern, 1U);

    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 3, .value = raw_bool(true)}};  // d2.valve
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(hal.write_outputs(channel, *state, writes, results),
              HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_TRUE(lines.lines[9].level);
    EXPECT_EQ(lines.lines[9].writes, 1U);
    EXPECT_EQ(lines.lines[5].writes, 0U);
    EXPECT_FALSE(lines.lines[5].level);
}

TEST_F(TestHalChannelTest, FailuresAreScripted) {
    compile("hold");
    // A failure requests no line and leaves no state (13.5).
    lines().absent = true;
    EXPECT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::ABSENT);
    EXPECT_EQ(state(), nullptr);
    EXPECT_FALSE(lines().lines[5].requested);
    lines().absent = false;
    lines().failing_open = true;
    EXPECT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::FAILED);
    EXPECT_EQ(state(), nullptr);
    EXPECT_FALSE(lines().lines[5].requested);
    lines().failing_open = false;
    ASSERT_EQ(hal().open_channel(channel(), OpenKind::START, state()),
              HalStatus::OK);
    std::array<DeliveredSample, 4> storage{};
    SampleSink sink(storage);
    lines().failing_reads = 1;
    EXPECT_EQ(hal().read_inputs(channel(), *state(), sink), HalStatus::FAILED);
    EXPECT_EQ(hal().read_inputs(channel(), *state(), sink), HalStatus::OK);
    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 1, .value = raw_bool(true)}};
    std::array<HalWriteResult, 1> results{};
    lines().refusing_writes = 1;
    (void)hal().write_outputs(channel(), *state(), writes, results);
    EXPECT_EQ(results[0], HalWriteResult::REFUSED);
    lines().unknown_writes = 1;
    (void)hal().write_outputs(channel(), *state(), writes, results);
    EXPECT_EQ(results[0], HalWriteResult::UNKNOWN);
    lines().unusable = true;
    (void)hal().write_outputs(channel(), *state(), writes, results);
    EXPECT_EQ(results[0], HalWriteResult::NOT_WRITTEN);
    lines().unusable = false;
    // A write to an input point is not a write the line can take.
    const std::array<HalWrite, 1> to_input{
        HalWrite{.point = 0, .value = raw_bool(true)}};
    (void)hal().write_outputs(channel(), *state(), to_input, results);
    EXPECT_EQ(results[0], HalWriteResult::NOT_WRITTEN);
}

// An output that is not requested (13.4; D-411) is opened at no level,
// whatever its safe value and the open's kind.
TEST(OpensAtSafe, NeverForAnOutputNotRequested) {
    CompiledOutput output;
    output.fail_safe.safe = OrderChoice{};
    for (const OpenKind kind : {OpenKind::START, OpenKind::REOPEN}) {
        output.fail_safe.at_start = AtStart::SAFE;
        EXPECT_TRUE(opens_at_safe(output, kind));
        output.fail_safe.at_start = AtStart::NOT_REQUESTED;
        EXPECT_FALSE(opens_at_safe(output, kind));
    }
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
