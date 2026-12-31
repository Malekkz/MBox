// The descriptor estimate (#107 107-e2b): each term from the code that
// opens it, the gpio packing as gpio_open's, and a reload at the larger of
// a channel's two counts.

#include "scada/io/files_estimate.h"
#include "io_fixture.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/io/io_hal.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using test::compile_io;
using test::io_tree;
using test::IoCompiled;

// `count` digital inputs from line `first`, each with `keys` added.
std::string inputs(int count, int first = 0, const std::string& keys = {}) {
    std::string text;
    for (int at = 0; at < count; ++at) {
        text += "          - { name: in" + std::to_string(first + at) +
                ", address: { line: " + std::to_string(first + at) +
                ", direction: input" + keys + " } }\n";
    }
    return text;
}

// `count` output lines from line `first`, each with its output.
struct Outputs {
    std::string points;
    std::string outputs;
};
Outputs outputs(int count, int first) {
    Outputs out;
    for (int at = 0; at < count; ++at) {
        const std::string name = "out" + std::to_string(first + at);
        out.points += "          - { name: " + name +
                      ", access: rw, storage: volatile, address: { line: " +
                      std::to_string(first + at) +
                      ", direction: output, at_start: safe } }\n";
        out.outputs += "  - { name: ";
        out.outputs += name;
        out.outputs +=
            "_cmd, area: a, safe_state: off, kind: single, "
            "target: d1.";
        out.outputs += name;
        out.outputs += ", no_feedback: true }\n";
    }
    return out;
}

IoCompiled compiled(const std::string& channel, const std::string& points,
                    const std::string& outputs_list = {}) {
    IoCompiled out = compile_io(io_tree(channel, points, outputs_list));
    EXPECT_TRUE(out.status.ok()) << out.errors;
    return out;
}

TEST(FilesEstimate, TheFixedSetIsTwentyEightNamedDescriptors) {
    EXPECT_EQ(FIXED_DESCRIPTORS,
              3U + 1U + 1U + 1U + 1U + 2U + 2U + 1U + 6U + 2U + 8U);
}

TEST(FilesEstimate, ASimulatorChannelAddsTheStateFileOnce) {
    const IoCompiled one = compiled("backend: simulator", inputs(3));
    const FileEstimate estimate = estimate_files(nullptr, one.config);
    EXPECT_EQ(estimate.fixed, FIXED_DESCRIPTORS);
    EXPECT_EQ(estimate.commands, 0U);
    EXPECT_EQ(estimate.channels, 1U);
    EXPECT_EQ(total(estimate), FIXED_DESCRIPTORS + 1);
}

TEST(FilesEstimate, AnIioChannelHoldsOneAttributePerPoint) {
    const IoCompiled iio = compiled(
        "backend: iio, device: adc",
        "          - { name: a, address: { channel: in_voltage0 } }\n"
        "          - { name: b, address: { channel: in_voltage1 } }\n"
        "          - { name: c, address: { channel: in_voltage2 } }\n");
    EXPECT_EQ(estimate_files(nullptr, iio.config).channels, 3U);
}

TEST(FilesEstimate, ADisabledOrNotRunChannelHoldsNone) {
    IoCompiled iio = compiled(
        "backend: iio, device: adc",
        "          - { name: a, address: { channel: in_voltage0 } }\n");
    iio.config.channels.at(0).enabled = false;
    EXPECT_EQ(estimate_files(nullptr, iio.config).channels, 0U);
    iio.config.channels.at(0).enabled = true;
    iio.config.channels.at(0).not_run = "a reason";
    EXPECT_EQ(estimate_files(nullptr, iio.config).channels, 0U);
}

TEST(FilesEstimate, CommandSourcesAddTheirQueuesThreadAndOneLinkPerChannel) {
    IoCompiled two = compiled("backend: simulator", inputs(1));
    two.config.sources = {"cmd", "t1"};
    const FileEstimate estimate = estimate_files(nullptr, two.config);
    // 2 x (1 result queue + 16 command queue files) + 4 + 1 channel.
    EXPECT_EQ(estimate.commands, (2 * (1 + QUEUE_FILES)) + 4 + 1);
}

// The HAL's admission uses this estimate and no other: admitted at a limit
// of exactly the estimate, refused one under it, at the start and at a
// reload alike.
TEST(IoHalAdmit, RefusesExactlyWhenTheEstimateExceedsTheLimit) {
    const IoCompiled first = compiled("backend: simulator", inputs(3));
    IoCompiled second = compiled("backend: simulator", inputs(3));
    second.config.sources = {"cmd"};
    const test::TestClock clock;
    IoHal hal(clock);
    const std::uint64_t start = total(estimate_files(nullptr, first.config));
    hal.limit_files_for_test(start);
    EXPECT_TRUE(hal.admit(nullptr, first.config).ok());
    hal.limit_files_for_test(start - 1);
    const Status refused = hal.admit(nullptr, first.config);
    EXPECT_EQ(refused.code(), StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(refused.message().starts_with("io-files-short"));

    const std::uint64_t reload =
        total(estimate_files(&first.config, second.config));
    EXPECT_GT(reload, start);
    hal.limit_files_for_test(reload);
    EXPECT_TRUE(hal.admit(&first.config, second.config).ok());
    hal.limit_files_for_test(reload - 1);
    EXPECT_FALSE(hal.admit(&first.config, second.config).ok());
}

TEST(IoHalAdmit, TheProcessLimitAdmitsASmallConfiguration) {
    const IoCompiled small = compiled("backend: simulator", inputs(1));
    const test::TestClock clock;
    const IoHal hal(clock);
    EXPECT_TRUE(hal.admit(nullptr, small.config).ok());
}

#if SCADA_IO_GPIO_V2

constexpr const char* GPIO = "backend: gpio, chip: board";

TEST(FilesEstimate, AGpioChannelPacksItsInputsAsTheOpenDoes) {
    // 64 lines of the same flags: one request, and the chip.
    EXPECT_EQ(
        estimate_files(nullptr, compiled(GPIO, inputs(64)).config).channels,
        2U);
    // 65: two requests.
    EXPECT_EQ(
        estimate_files(nullptr, compiled(GPIO, inputs(65)).config).channels,
        3U);
}

TEST(FilesEstimate, DistinctDebouncePeriodsSplitARequestPastTenAttributes) {
    std::string points;
    for (int at = 0; at < 11; ++at) {
        points += inputs(1, at, ", debounce: " + std::to_string(at + 1) + "ms");
    }
    // Eleven distinct periods: ten attributes fill the first request.
    EXPECT_EQ(estimate_files(nullptr, compiled(GPIO, points).config).channels,
              3U);
}

// The channel as it will be once gpio outputs are served: not run sets it
// disabled too (DI 11.3).
void serve_outputs(IoCompiled& compiled) {
    compiled.config.channels.at(0).not_run.clear();
    compiled.config.channels.at(0).enabled = true;
}

TEST(FilesEstimate, EachOutputHasARequestOfItsOwn) {
    const Outputs three = outputs(3, 10);
    IoCompiled channel =
        compiled(GPIO, inputs(2) + three.points, three.outputs);
    // In this build a gpio channel with outputs is not run (D-305 as amended
    // by 107-e2's Q5): it holds nothing.
    ASSERT_FALSE(channel.config.channels.at(0).not_run.empty());
    EXPECT_EQ(estimate_files(nullptr, channel.config).channels, 0U);
    // Once its outputs are served: one input request, three output lines,
    // the chip.
    serve_outputs(channel);
    EXPECT_EQ(estimate_files(nullptr, channel.config).channels, 5U);
}

TEST(FilesEstimate, AReloadCountsEachChannelAtItsLargerCount) {
    const Outputs five = outputs(5, 100);
    const Outputs two = outputs(2, 100);
    IoCompiled before = compiled(GPIO, inputs(1) + five.points, five.outputs);
    IoCompiled after = compiled(GPIO, inputs(70) + two.points, two.outputs);
    // As if their outputs were served (see above).
    serve_outputs(before);
    serve_outputs(after);
    // Before: 1 + 5 + 1 = 7; after: 2 + 2 + 1 = 5; the larger, 7.
    EXPECT_EQ(estimate_files(nullptr, before.config).channels, 7U);
    EXPECT_EQ(estimate_files(nullptr, after.config).channels, 5U);
    EXPECT_EQ(estimate_files(&before.config, after.config).channels, 7U);
    EXPECT_EQ(estimate_files(&after.config, before.config).channels, 7U);
}

#endif

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
