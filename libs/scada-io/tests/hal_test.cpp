// The simulator backend's calls (driver interface contract 13, 14; #107,
// D-307): open with `at_start`, the inputs' profiles at the time since the
// open, the writes of both calls, and FAILED for a backend not built.

#include "scada/driver/hal.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/raw_value.h"
#include "scada/io/io_hal.h"
#include "simulator.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using test::compile_io;
using test::IoCompiled;
using test::TestClock;

// Points by index within the channel: 0 `level` (analog ramp 0..10 over
// 1 s), 1 `button` (digital square of 1 s), 2 `lamp` (output line,
// `at_start` as given; safe state on), 3 `horn` (output line, safe state
// on, `at_start: safe`).
std::string sim_tree(const std::string& lamp_at_start) {
    return test::io_tree(
        "backend: simulator",
        "          - { name: level, address: { channel: level, profile: { "
        "type: ramp, max: 10, period: 1s } } }\n"
        "          - { name: button, address: { line: 1, direction: input, "
        "profile: { type: square, period: 1s } } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: " +
            lamp_at_start +
            " } }\n"
            "          - { name: horn, access: rw, storage: volatile, address: "
            "{ line: 3, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.horn, no_feedback: true }\n");
}

struct Opened {
    IoCompiled compiled;
    TestClock clock;
    std::unique_ptr<IoHal> hal;
    std::unique_ptr<HalChannelState> state;
};

void open(Opened& out, const std::string& lamp_at_start = "hold",
          bool device_enabled = true) {
    out.compiled = compile_io(sim_tree(lamp_at_start));
    ASSERT_TRUE(out.compiled.status.ok()) << out.compiled.errors;
    out.compiled.config.channels.at(0).devices.at(0).enabled = device_enabled;
    out.hal = std::make_unique<IoHal>(out.clock);
    ASSERT_EQ(out.hal->open_channel(out.compiled.config.channels.at(0),
                                    driver::OpenKind::START, out.state),
              HalStatus::OK);
    ASSERT_NE(out.state, nullptr);
}

// The samples of one read, by point index; -1 for a point not read.
std::array<double, 4> read(Opened& opened) {
    std::array<driver::DeliveredSample, 8> storage{};
    driver::SampleSink sink(storage);
    EXPECT_EQ(opened.hal->read_inputs(opened.compiled.config.channels.at(0),
                                      *opened.state, sink),
              HalStatus::OK);
    std::array<double, 4> values{-1, -1, -1, -1};
    for (const driver::DeliveredSample& sample : sink.samples()) {
        const driver::RawValue& raw = sample.sample.raw;
        values.at(sample.point) = raw.kind == driver::RawKind::BOOL
                                      ? static_cast<double>(raw.number_u)
                                      : raw.number_f;
    }
    return values;
}

std::optional<bool> level(const Opened& opened, std::uint32_t point) {
    return detail::simulator_level(*opened.state, point);
}

// `at_start` (B.2, D-308): `safe` drives the safe state at the open, `hold`
// keeps the level found (0 in fresh private memory).
TEST(IoHal, AtStartPlacesTheOutputLinesAtTheOpen) {
    Opened held;
    open(held, "hold");
    EXPECT_EQ(level(held, 2), false);  // not its safe state
    EXPECT_EQ(level(held, 3), true);   // horn: safe state on
    Opened safe;
    open(safe, "safe");
    EXPECT_EQ(level(safe, 2), true);  // lamp: safe state on
    EXPECT_EQ(level(safe, 3), true);
    EXPECT_EQ(level(safe, 4), std::nullopt);
}

// The open after a generation change requests an output at the level given,
// whatever its safe state (DI 13.5; D-355).
TEST(IoHal, TheOpenPlacesAnOutputAtTheLevelGiven) {
    Opened opened;
    open(opened, "safe");
    ASSERT_EQ(level(opened, 2), true);  // the lamp's safe state
    driver::CompiledChannel& channel = opened.compiled.config.channels.at(0);
    opened.hal->close_channel(channel, *opened.state);
    opened.state.reset();
    driver::OutputFailSafe& lamp =
        channel.devices.at(0).outputs.at(0).fail_safe;
    lamp.at_start = driver::AtStart::LEVEL;
    lamp.start_level = driver::raw_bool(false);
    ASSERT_EQ(opened.hal->open_channel(channel, driver::OpenKind::START,
                                       opened.state),
              HalStatus::OK);
    EXPECT_EQ(level(opened, 2), false);  // not `safe`
    EXPECT_EQ(level(opened, 3), true);
    opened.hal->close_channel(channel, *opened.state);
    opened.state.reset();
    lamp.start_level = driver::raw_bool(true);
    ASSERT_EQ(opened.hal->open_channel(channel, driver::OpenKind::START,
                                       opened.state),
              HalStatus::OK);
    EXPECT_EQ(level(opened, 2), true);  // not `hold`, 0 in fresh memory
}

// Nothing is sent to a disabled device (DI 3.5; #517): its `safe` outputs
// are not placed at the open, a write to one is refused and stores nothing,
// and it has no sample.
TEST(IoHal, ADisabledDevicesLinesAreNeitherPlacedNorWrittenNorRead) {
    Opened opened;
    open(opened, "safe", false);
    EXPECT_EQ(level(opened, 2), false);  // its safe state is on
    EXPECT_EQ(level(opened, 3), false);
    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 2, .value = driver::raw_bool(true)}};
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(opened.hal->write_outputs(opened.compiled.config.channels.at(0),
                                        *opened.state, writes, results),
              HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::REFUSED);
    EXPECT_EQ(level(opened, 2), false);
    EXPECT_EQ(read(opened), (std::array<double, 4>{-1, -1, -1, -1}));
}

// The `on` and `off` patterns of an order and every fail-safe value carry the
// raw pattern alone (DI 8.4, `fail_safe_raw`): the line takes its level from
// there.
TEST(IoHal, AWriteTakesItsLevelFromThePattern) {
    Opened opened;
    open(opened, "hold");
    ASSERT_EQ(level(opened, 2), false);
    const std::array<HalWrite, 1> writes{HalWrite{
        .point = 2,
        .value = driver::RawValue{
            .kind = driver::RawKind::UNSIGNED, .width = 1, .pattern = 1}}};
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(opened.hal->set_safe_state(opened.compiled.config.channels.at(0),
                                         *opened.state, writes, results),
              HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_EQ(level(opened, 2), true);
}

TEST(IoHal, TheInputsFollowTheirProfilesFromTheOpen) {
    Opened opened;
    open(opened);
    std::array<double, 4> values = read(opened);
    EXPECT_EQ(values[0], 0);
    EXPECT_EQ(values[1], 1);
    EXPECT_EQ(values[2], -1);  // output lines give no sample
    EXPECT_EQ(values[3], -1);
    opened.clock.now_ns += 600'000'000;
    values = read(opened);
    EXPECT_DOUBLE_EQ(values[0], 6);
    EXPECT_EQ(values[1], 0);
}

// A simulator has no kernel: every `debounce` of a digital input is done in
// the decode (DI 13.1; the committee's Q5 on #524, D-350). The channel of
// `points`, opened.
void open_points(Opened& out, std::string_view points) {
    out.compiled = compile_io(test::io_tree("backend: simulator", points));
    ASSERT_TRUE(out.compiled.status.ok()) << out.compiled.errors;
    out.hal = std::make_unique<IoHal>(out.clock);
    ASSERT_EQ(out.hal->open_channel(out.compiled.config.channels.at(0),
                                    driver::OpenKind::START, out.state),
              HalStatus::OK);
}

constexpr std::int64_t NS_MS = 1'000'000;

// The first point read every 5 ms for `until_ms` from the open: the times
// at which it was not `expected(ms)`.
template <typename Expected>
std::vector<std::int64_t> read_every_5ms(Opened& opened, std::int64_t until_ms,
                                         std::size_t point, Expected expected) {
    std::vector<std::int64_t> wrong;
    const std::int64_t start = opened.clock.now_ns;
    for (std::int64_t after_ms = 0; after_ms <= until_ms; after_ms += 5) {
        opened.clock.now_ns = start + after_ms * NS_MS;
        if (read(opened).at(point) != expected(after_ms)) {
            wrong.push_back(after_ms);
        }
    }
    return wrong;
}

// A square of 20 ms (high 10 ms, low 10 ms) behind a 30 ms debounce never
// leaves its first level.
TEST(IoHal, ASimulatorInputChatteringFasterThanItsDebounceStaysPut) {
    Opened opened;
    open_points(opened,
                "          - { name: chatter, address: { line: 1, direction: "
                "input, debounce: 30ms, profile: { type: square, period: 20ms "
                "} } }\n");
    EXPECT_TRUE(read_every_5ms(opened, 700, 0, [](std::int64_t) {
                    return 1.0;
                }).empty());
}

// High for 500 ms then low, behind 100 ms: low 100 ms after its first low
// sample, not 1 ns before.
TEST(IoHal, ASimulatorInputChangesAtItsDebounce) {
    const std::string slow =
        "          - { name: slow, address: { line: 2, direction: input, "
        "debounce: 100ms, profile: { type: square, period: 1s } } }\n";
    Opened every;
    open_points(every, slow);
    EXPECT_TRUE(read_every_5ms(every, 700, 0, [](std::int64_t after_ms) {
                    return after_ms < 600 ? 1.0 : 0.0;
                }).empty());
    Opened exact;
    open_points(exact, slow);
    const std::int64_t from = exact.clock.now_ns;
    for (const std::int64_t offset_ns :
         {std::int64_t{0}, 500 * NS_MS, 600 * NS_MS - 1}) {
        exact.clock.now_ns = from + offset_ns;
        EXPECT_EQ(read(exact)[0], 1) << offset_ns << " ns";
    }
    exact.clock.now_ns = from + 600 * NS_MS;
    EXPECT_EQ(read(exact)[0], 0);
}

// Point 0 written `ordered`, by a fail-safe write if `safe`: the level then
// on the wire is its inverse, the line being `active_low`.
::testing::AssertionResult wire_after(Opened& opened, bool ordered, bool safe) {
    const driver::CompiledChannel& channel =
        opened.compiled.config.channels.at(0);
    const std::array<HalWrite, 1> write{
        HalWrite{.point = 0, .value = driver::raw_bool(ordered)}};
    std::array<HalWriteResult, 1> results{};
    const HalStatus status =
        safe
            ? opened.hal->set_safe_state(channel, *opened.state, write, results)
            : opened.hal->write_outputs(channel, *opened.state, write, results);
    if (status != HalStatus::OK || level(opened, 0) != !ordered) {
        return ::testing::AssertionFailure()
               << "ordered " << ordered << (safe ? ", a fail-safe write" : "");
    }
    return ::testing::AssertionSuccess();
}

// `active_low` on the simulator, as on a gpio line (#664, CS B.3): the
// level on the wire is the inverse of what is ordered, at the open's safe
// placement, on a write and on a fail-safe write.
TEST(IoHal, AnActiveLowSimulatorOutputIsInvertedOnTheWire) {
    Opened opened;
    opened.compiled = compile_io(test::io_tree(
        "backend: simulator",
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: safe, active_low: true } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    ASSERT_TRUE(opened.compiled.status.ok()) << opened.compiled.errors;
    const driver::CompiledChannel& channel =
        opened.compiled.config.channels.at(0);
    opened.hal = std::make_unique<IoHal>(opened.clock);
    ASSERT_EQ(opened.hal->open_channel(channel, driver::OpenKind::START,
                                       opened.state),
              HalStatus::OK);
    EXPECT_EQ(level(opened, 0), false);  // safe state on: low on the wire
    EXPECT_TRUE(wire_after(opened, true, false));
    EXPECT_TRUE(wire_after(opened, false, false));
    EXPECT_TRUE(wire_after(opened, true, true));  // the fail-safe write
}

// And an input: its line at 1 reads 0 where it is `active_low`.
TEST(IoHal, AnActiveLowSimulatorInputReadsInverted) {
    Opened opened;
    opened.compiled = compile_io(test::io_tree(
        "backend: simulator",
        "          - { name: low, address: { line: 1, direction: input, "
        "active_low: true, profile: { type: constant, value: 1 } } }\n"
        "          - { name: plain, address: { line: 4, direction: input, "
        "profile: { type: constant, value: 1 } } }\n"));
    ASSERT_TRUE(opened.compiled.status.ok()) << opened.compiled.errors;
    opened.hal = std::make_unique<IoHal>(opened.clock);
    ASSERT_EQ(opened.hal->open_channel(opened.compiled.config.channels.at(0),
                                       driver::OpenKind::START, opened.state),
              HalStatus::OK);
    const std::array<double, 4> values = read(opened);
    EXPECT_EQ(values[0], 0.0);
    EXPECT_EQ(values[1], 1.0);
}

TEST(IoHal, TheWritesOfBothCallsAreStoredOnOutputLinesOnly) {
    Opened opened;
    open(opened);
    const driver::CompiledChannel& channel =
        opened.compiled.config.channels.at(0);
    const std::array<HalWrite, 4> writes{
        HalWrite{.point = 2, .value = driver::raw_bool(true)},
        HalWrite{.point = 1, .value = driver::raw_bool(true)},  // an input
        HalWrite{.point = 0, .value = driver::raw_bool(true)},  // analog
        HalWrite{.point = 9, .value = driver::raw_bool(true)},  // none
    };
    std::array<HalWriteResult, 4> results{};
    ASSERT_EQ(
        opened.hal->write_outputs(channel, *opened.state, writes, results),
        HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_EQ(results[1], HalWriteResult::REFUSED);
    EXPECT_EQ(results[2], HalWriteResult::REFUSED);
    EXPECT_EQ(results[3], HalWriteResult::REFUSED);
    EXPECT_EQ(level(opened, 2), true);
    std::array<HalWriteResult, 4> safe{};
    ASSERT_EQ(opened.hal->set_safe_state(channel, *opened.state, writes, safe),
              HalStatus::OK);
    EXPECT_EQ(safe, results);
    // Results of another length than the writes: nothing is written.
    std::array<HalWriteResult, 1> short_results{};
    EXPECT_EQ(opened.hal->write_outputs(channel, *opened.state, writes,
                                        short_results),
              HalStatus::FAILED);
    opened.hal->close_channel(channel, *opened.state);
}

#if !SCADA_IO_GPIO_V2
// `gpio` where <linux/gpio.h> has no version 2 (D-345); the backend's own
// refusals are gpio_backend_test's, the `iio` backend's iio_backend_test's.
TEST(IoHal, AChannelOfABackendNotBuiltFailsToOpen) {
    const IoCompiled compiled = compile_io(test::io_tree(
        "backend: gpio, chip: board",
        "          - { name: b, address: { line: 1, direction: input } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const TestClock clock;
    const IoHal hal(clock);
    std::unique_ptr<HalChannelState> state;
    EXPECT_EQ(hal.open_channel(compiled.config.channels.at(0),
                               driver::OpenKind::START, state),
              HalStatus::FAILED);
    EXPECT_EQ(state, nullptr);
}
#endif

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
