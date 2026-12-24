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
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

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
    ASSERT_EQ(
        out.hal->open_channel(out.compiled.config.channels.at(0), out.state),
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
// the decode (DI 13.1; the committee's Q5 on #524, D-350). `chatter`, a
// square of 20 ms (high 10 ms, low 10 ms) behind a 30 ms debounce, never
// leaves its first level; `slow`, high for 500 ms then low, behind 100 ms,
// goes low 100 ms after its first low sample, not 1 ns before. Read every
// 5 ms by the test's clock.
TEST(IoHal, ASimulatorInputIsDebouncedInTheDecode) {
    constexpr std::int64_t NS_MS = 1'000'000;
    Opened opened;
    opened.compiled = compile_io(test::io_tree(
        "backend: simulator",
        "          - { name: chatter, address: { line: 1, direction: input, "
        "debounce: 30ms, profile: { type: square, period: 20ms } } }\n"
        "          - { name: slow, address: { line: 2, direction: input, "
        "debounce: 100ms, profile: { type: square, period: 1s } } }\n"));
    ASSERT_TRUE(opened.compiled.status.ok()) << opened.compiled.errors;
    opened.hal = std::make_unique<IoHal>(opened.clock);
    ASSERT_EQ(opened.hal->open_channel(opened.compiled.config.channels.at(0),
                                       opened.state),
              HalStatus::OK);
    const std::int64_t start = opened.clock.now_ns;
    for (std::int64_t ms = 0; ms <= 700; ms += 5) {
        opened.clock.now_ns = start + ms * NS_MS;
        const std::array<double, 4> values = read(opened);
        EXPECT_EQ(values[0], 1) << "chatter at " << ms << " ms";
        EXPECT_EQ(values[1], ms < 600 ? 1 : 0) << "slow at " << ms << " ms";
    }
    Opened again;
    again.compiled = compile_io(test::io_tree(
        "backend: simulator",
        "          - { name: slow, address: { line: 2, direction: input, "
        "debounce: 100ms, profile: { type: square, period: 1s } } }\n"));
    ASSERT_TRUE(again.compiled.status.ok()) << again.compiled.errors;
    again.hal = std::make_unique<IoHal>(again.clock);
    ASSERT_EQ(again.hal->open_channel(again.compiled.config.channels.at(0),
                                      again.state),
              HalStatus::OK);
    const std::int64_t from = again.clock.now_ns;
    for (const std::int64_t at : {std::int64_t{0}, 500 * NS_MS,
                                  600 * NS_MS - 1}) {
        again.clock.now_ns = from + at;
        EXPECT_EQ(read(again)[0], 1) << at << " ns";
    }
    again.clock.now_ns = from + 600 * NS_MS;
    EXPECT_EQ(read(again)[0], 0);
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

// `iio` (107-h); the `gpio` backend's own refusals are gpio_backend_test's.
TEST(IoHal, AChannelOfABackendNotBuiltFailsToOpen) {
    const IoCompiled compiled = compile_io(test::io_tree(
        "backend: iio, device: adc0",
        "          - { name: v, address: { channel: in_voltage0 } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const TestClock clock;
    const IoHal hal(clock);
    std::unique_ptr<HalChannelState> state;
    EXPECT_EQ(hal.open_channel(compiled.config.channels.at(0), state),
              HalStatus::FAILED);
    EXPECT_EQ(state, nullptr);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
