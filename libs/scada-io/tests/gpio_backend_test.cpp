// The `gpio` backend, inputs only (driver interface contract 13;
// configuration schemas contract annex B; #107 slice 107-g, D-345), on a
// kernel the test makes up (`gpio_fake_kernel.h`): the chip found by its
// label, what the backend does when the kernel lacks what it needs, the
// line requests and their settings, the read of the cycle, and the release
// of every line.

#include "gpio_fake_kernel.h"
#include "gpio_uapi.h"
#include "io_fixture.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"
#include "scada/io/binding.h"
#include "scada/io/gpio_kernel.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"

#include <gtest/gtest.h>
#include <linux/gpio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::DeliveredSample;
using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using test::compile_io;
using test::FakeChip;
using test::FakeKernel;
using test::IoCompiled;
using test::TestClock;

constexpr std::string_view CHANNEL = "backend: gpio, chip: board";

// The records a logger delivered, each as "LEVEL|message|KEY=value|...".
class Records {
public:
    void add(std::string line) {
        const std::lock_guard<std::mutex> hold(mutex_);
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> lines() const {
        const std::lock_guard<std::mutex> hold(mutex_);
        return lines_;
    }
    [[nodiscard]] std::size_t count(std::string_view part) const {
        std::size_t found = 0;
        for (const std::string& line : lines()) {
            if (line.find(part) != std::string::npos) {
                ++found;
            }
        }
        return found;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
};

class RecordsSink final : public LogSink {
public:
    explicit RecordsSink(Records& records) : records_(&records) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        try {
            std::string line = std::to_string(static_cast<int>(record.level)) +
                               "|" + std::string(record.message);
            for (const LogField& field : record.fields) {
                line.append("|").append(field.key).append("=").append(
                    field.value);
            }
            records_->add(std::move(line));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    Records* records_;
};

// A whole tree, for a fixture.
struct Tree {
    std::string yaml;
};

// A channel of `points` on the chip `board`, compiled, and an I/O HAL on
// the fake kernel whose records go to `records` once `logger` is reset.
struct Fixture {
    explicit Fixture(std::string_view points,
                     std::string_view channel = CHANNEL)
        : Fixture(Tree{test::io_tree(channel, points)}) {}

    explicit Fixture(
        const Tree& tree,
        std::optional<std::int64_t> scan_period_ns = std::nullopt) {
        compiled = compile_io(tree.yaml, scan_period_ns);
        Result<Logger> made =
            Logger::create(std::make_unique<RecordsSink>(records),
                           LoggerOptions{.component = "scada-io-test",
                                         .min_level = LogLevel::DEBUG});
        if (made.ok()) {
            logger.emplace(std::move(made).value());
        }
        hal = std::make_unique<IoHal>(clock, logger ? &*logger : nullptr,
                                      sim::SimWriter::IO, &kernel);
    }

    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled.config.channels.at(0);
    }

    HalStatus open() {
        return hal->open_channel(channel(), driver::OpenKind::START, state);
    }

    // The samples of one read, by point index; empty on FAILED.
    std::map<std::uint32_t, bool> read(HalStatus& status) const {
        std::array<DeliveredSample, 256> storage{};
        driver::SampleSink sink(storage);
        status = hal->read_inputs(channel(), *state, sink);
        std::map<std::uint32_t, bool> out;
        for (const DeliveredSample& each : sink.samples()) {
            out[each.point] = each.sample.raw.number_u != 0;
        }
        return out;
    }

    // Every record so far; the logger is gone afterwards.
    std::vector<std::string> records_now() {
        logger.reset();
        return records.lines();
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's fixture, read and set by the test
    TestClock clock;
    FakeKernel kernel;
    Records records;
    std::optional<Logger> logger;
    IoCompiled compiled;
    std::unique_ptr<IoHal> hal;
    std::unique_ptr<HalChannelState> state;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)
};

// The flags and debounce period of each of `count` lines from offset 0 of
// the first chip, as the requests that hold them give them.
std::vector<std::pair<std::uint64_t, std::uint32_t>> settings_of(
    const FakeKernel& kernel, std::uint32_t count) {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> out;
    for (std::uint32_t offset = 0; offset < count; ++offset) {
        std::uint64_t flags = 0;
        std::uint32_t debounce = 0;
        if (!kernel.settings_of(0, offset, flags, debounce)) {
            flags = UINT64_MAX;  // not held: no request gives it settings
        }
        out.emplace_back(flags, debounce);
    }
    return out;
}

// The number of lines of each request made, in order.
std::vector<std::uint32_t> request_sizes(const FakeKernel& kernel) {
    std::vector<std::uint32_t> out;
    out.reserve(kernel.requests_made.size());
    for (const gpio_v2_line_request& each : kernel.requests_made) {
        out.push_back(each.num_lines);
    }
    return out;
}

std::string input(std::string_view name, std::string_view line,
                  std::string_view more = {}) {
    std::string text = "          - { name: ";
    text += name;
    text += ", address: { line: ";
    text += line;
    text += ", direction: input";
    text += more;
    text += " } }\n";
    return text;
}

std::size_t count_in(const std::vector<std::string>& lines,
                     std::string_view part) {
    std::size_t found = 0;
    for (const std::string& line : lines) {
        if (line.find(part) != std::string::npos) {
            ++found;
        }
    }
    return found;
}

// Inputs on the chips `other` and `board`: `a` by offset 2, `b` by the
// name of line 5, `c` by offset 7 of `board`.
constexpr std::string_view THREE_INPUTS =
    "          - { name: a, address: { line: 2, direction: input } }\n"
    "          - { name: b, address: { line: line5, direction: input } }\n"
    "          - { name: c, address: { line: 7, direction: input } }\n";

void two_chips(FakeKernel& kernel) {
    kernel.add_chip("gpiochip0", "other", 4);
    kernel.add_chip("gpiochip1", "board", 8);
}

// A channel of inputs runs: its lines are requested on the chip of its
// label, a line named or given by offset, in one request, and the chip is
// closed after.
TEST(GpioBackend, TheInputsOfAChipFoundByItsLabelAreRequested) {
    Fixture fixture(THREE_INPUTS);
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    EXPECT_TRUE(fixture.channel().not_run.empty());
    two_chips(fixture.kernel);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    ASSERT_NE(fixture.state, nullptr);
    EXPECT_EQ(fixture.kernel.held_offsets(1),
              (std::set<std::uint32_t>{2, 5, 7}));
    EXPECT_EQ(fixture.kernel.held_offsets(0), std::set<std::uint32_t>{});
    EXPECT_EQ(fixture.kernel.open_chips, 0) << "the chip is closed after";
    ASSERT_EQ(fixture.kernel.requests_made.size(), 1U);
    EXPECT_EQ(gpio::name_of(fixture.kernel.requests_made[0].consumer),
              "scada-io");
}

// Its reads follow the lines, by the point's index within the channel;
// the close releases every line.
TEST(GpioBackend, TheInputsFollowTheLines) {
    Fixture fixture(THREE_INPUTS);
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    two_chips(fixture.kernel);
    fixture.kernel.chip_model[1].lines[5].high = true;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    HalStatus status = HalStatus::FAILED;
    std::map<std::uint32_t, bool> samples = fixture.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    EXPECT_EQ(samples, (std::map<std::uint32_t, bool>{
                           {0, false}, {1, true}, {2, false}}));
    fixture.kernel.chip_model[1].lines[5].high = false;
    fixture.kernel.chip_model[1].lines[7].high = true;
    samples = fixture.read(status);
    EXPECT_EQ(samples, (std::map<std::uint32_t, bool>{
                           {0, false}, {1, false}, {2, true}}));

    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    EXPECT_TRUE(fixture.kernel.live.empty()) << "every line is released";
}

// `active_low`, `bias` and `debounce` are the kernel's: they go in the
// request, line by line (B.2).
TEST(GpioBackend, EachLineIsRequestedWithItsSettings) {
    Fixture fixture(input("plain", "0") +
                    input("low", "1", ", active_low: true") +
                    input("up", "2", ", bias: pull_up") +
                    input("down", "3", ", bias: pull_down, debounce: 20ms") +
                    input("bounce", "4", ", debounce: 5ms"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.kernel.add_chip("gpiochip0", "board", 8);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const std::uint64_t input_flag = GPIO_V2_LINE_FLAG_INPUT;
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> expected{
        {input_flag, 0},
        {input_flag | GPIO_V2_LINE_FLAG_ACTIVE_LOW, 0},
        {input_flag | GPIO_V2_LINE_FLAG_BIAS_PULL_UP, 0},
        {input_flag | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN, 20000},
        {input_flag, 5000}};
    EXPECT_EQ(settings_of(fixture.kernel, 5), expected);
    EXPECT_EQ(request_sizes(fixture.kernel), std::vector<std::uint32_t>{5});
}

// `count` inputs `p<n>` on lines 0 to count - 1.
std::string inputs(int count) {
    std::string points;
    for (int each = 0; each < count; ++each) {
        points += input("p" + std::to_string(each), std::to_string(each));
    }
    return points;
}

// 64 lines a request: more lines take another request, and a read gives
// every line, in both.
TEST(GpioBackend, LinesBeyondOneRequestTakeAnother) {
    Fixture many(inputs(70));
    ASSERT_TRUE(many.compiled.status.ok()) << many.compiled.errors;
    many.kernel.add_chip("gpiochip0", "board", 80);
    many.kernel.chip_model[0].lines[69].high = true;
    ASSERT_EQ(many.open(), HalStatus::OK);
    EXPECT_EQ(request_sizes(many.kernel), (std::vector<std::uint32_t>{64, 6}));
    HalStatus status = HalStatus::FAILED;
    const std::map<std::uint32_t, bool> samples = many.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    ASSERT_EQ(samples.size(), 70U);
    EXPECT_TRUE(samples.at(69));
    EXPECT_FALSE(samples.at(0));
}

// 10 attributes a request: eleven different debounce periods take a
// second request, and every line keeps its own.
TEST(GpioBackend, AttributesBeyondOneRequestTakeAnother) {
    std::string bouncing;
    for (int each = 0; each < 11; ++each) {
        bouncing += input("b" + std::to_string(each), std::to_string(each),
                          ", debounce: " + std::to_string(each + 1) + "ms");
    }
    Fixture settings(bouncing);
    ASSERT_TRUE(settings.compiled.status.ok()) << settings.compiled.errors;
    settings.kernel.add_chip("gpiochip0", "board", 16);
    ASSERT_EQ(settings.open(), HalStatus::OK);
    EXPECT_EQ(request_sizes(settings.kernel),
              (std::vector<std::uint32_t>{10, 1}));
    EXPECT_EQ(settings.kernel.requests_made.at(0).config.num_attrs, 10U);
    std::vector<std::pair<std::uint64_t, std::uint32_t>> expected;
    for (std::uint32_t offset = 0; offset < 11; ++offset) {
        expected.emplace_back(GPIO_V2_LINE_FLAG_INPUT, (offset + 1) * 1000);
    }
    EXPECT_EQ(settings_of(settings.kernel, 11), expected);
}

// The lines of a disabled device are not requested and not read (DI 3.5;
// the #517 erratum to 13.5).
TEST(GpioBackend, ADisabledDevicesLinesAreLeftAlone) {
    Fixture fixture(
        Tree{"channels:\n"
             "  - protocol: io\n"
             "    file: drivers/io/c1.yaml\n"
             "    channel: { name: c1, backend: gpio, chip: board }\n"
             "    devices:\n"
             "      - name: d1\n"
             "        enabled: false\n"
             "        points:\n" +
             input("off", "1") +
             "      - name: d2\n"
             "        points:\n" +
             input("on", "2")});
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.kernel.add_chip("gpiochip0", "board", 4);
    fixture.kernel.chip_model[0].lines[1].high = true;
    fixture.kernel.chip_model[0].lines[2].high = true;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_EQ(fixture.kernel.held_offsets(0), std::set<std::uint32_t>{2});
    HalStatus status = HalStatus::FAILED;
    EXPECT_EQ(fixture.read(status), (std::map<std::uint32_t, bool>{{1, true}}));
}

struct OpenCase {
    OpenCase(std::string name_is, std::string points_are,
             std::string channel_is, void (*kernel_is)(FakeKernel&),
             HalStatus expected_is, std::string reason_is,
             std::string record_points_are = {},
             void (*after_compile_is)(driver::CompiledConfig&) = nullptr)
        : name(std::move(name_is)),
          points(std::move(points_are)),
          channel(std::move(channel_is)),
          kernel(kernel_is),
          expected(expected_is),
          reason(std::move(reason_is)),
          record_points(std::move(record_points_are)),
          after_compile(after_compile_is) {}

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's case, read by the test
    std::string name;
    std::string points;
    std::string channel;
    // The kernel as the case has it.
    void (*kernel)(FakeKernel&);
    HalStatus expected;
    std::string reason;
    std::string record_points;  // the record's POINTS, if it has the field
    // Changes the compiled configuration before the open, if set.
    void (*after_compile)(driver::CompiledConfig&) = nullptr;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)
};

// NOLINTNEXTLINE(readability-identifier-naming): the name GoogleTest looks for
void PrintTo(const OpenCase& each, std::ostream* out) {
    *out << each.name;
}

void board_of_8(FakeKernel& kernel) {
    kernel.add_chip("gpiochip0", "board", 8);
}

// A tree validated before CF-669 (D-387) can still hold a name the
// kernel's field cannot: validation refuses one now, so these lengthen a
// valid compiled name to GPIO_NAME_BYTES, and the backend's own refusal at
// open (D-345) is what is tested.
void lengthen_line_name(driver::CompiledConfig& config) {
    auto* point = dynamic_cast<PointBinding*>(
        config.channels.at(0).devices.at(0).points.at(0).protocol.get());
    ASSERT_NE(point, nullptr);
    point->line_name = std::string(GPIO_NAME_BYTES, 'l');
}

void lengthen_chip_label(driver::CompiledConfig& config) {
    auto* channel =
        dynamic_cast<ChannelBinding*>(config.channels.at(0).protocol.get());
    ASSERT_NE(channel, nullptr);
    channel->chip = std::string(GPIO_NAME_BYTES, 'c');
}

class GpioOpenFails : public ::testing::TestWithParam<OpenCase> {};

// What the backend does when the kernel, the chip or a line is not as the
// channel needs: FAILED or ABSENT, never a channel half opened, no line
// left held, and the reason in one record (D-345).
// No state, no line held and no chip open after a failed open.
::testing::AssertionResult nothing_held(const Fixture& fixture) {
    if (fixture.state != nullptr) {
        return ::testing::AssertionFailure() << "a state was set";
    }
    if (!fixture.kernel.live.empty()) {
        return ::testing::AssertionFailure() << "a line was left held";
    }
    if (fixture.kernel.open_chips != 0) {
        return ::testing::AssertionFailure() << "a chip was left open";
    }
    return ::testing::AssertionSuccess();
}

// One record of the failed open, with the case's whole reason (so nothing
// was cut at a field's 96 bytes), its channel, and its points if any.
::testing::AssertionResult one_record(const std::vector<std::string>& records,
                                      const OpenCase& each) {
    const std::string points =
        each.record_points.empty() ? "" : "POINTS=" + each.record_points;
    const bool right =
        count_in(records, "gpio channel not opened") == 1 &&
        count_in(records, "MESSAGE_ID=io-gpio-channel-not-opened") == 1 &&
        count_in(records, each.reason) == 1 &&
        count_in(records, "CHANNEL=c1") == 1 &&
        count_in(records, "POINTS=") == (points.empty() ? 0U : 1U) &&
        (points.empty() || count_in(records, points) == 1);
    if (!right) {
        return ::testing::AssertionFailure()
               << ::testing::PrintToString(records);
    }
    return ::testing::AssertionSuccess();
}

TEST_P(GpioOpenFails, NothingIsLeftHeldAndTheReasonIsRecorded) {
    const OpenCase& each = GetParam();
    Fixture fixture(each.points, each.channel.empty() ? CHANNEL : each.channel);
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    if (each.after_compile != nullptr) {
        each.after_compile(fixture.compiled.config);
    }
    each.kernel(fixture.kernel);
    EXPECT_EQ(fixture.open(), each.expected);
    EXPECT_TRUE(nothing_held(fixture));
    // A retry with the same reason writes no second record (13.5).
    EXPECT_EQ(fixture.open(), each.expected);
    EXPECT_TRUE(one_record(fixture.records_now(), each));
}

INSTANTIATE_TEST_SUITE_P(
    Cases, GpioOpenFails,
    ::testing::Values(
        OpenCase{"NoGpio", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     kernel.support_is = gpio::Support::NO_GPIO;
                 },
                 HalStatus::FAILED, "the kernel has no GPIO"},
        OpenCase{"NoCharacterDevice", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     kernel.support_is = gpio::Support::NO_CDEV;
                     board_of_8(kernel);
                 },
                 HalStatus::FAILED, "has no character device"},
        OpenCase{"NoVersion2", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.line_info_error = ENOTTY;
                 },
                 HalStatus::FAILED, "no version 2"},
        OpenCase{"NoVersion2ByName", input("a", "line1"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.line_info_error = EINVAL;
                 },
                 HalStatus::FAILED, "no version 2"},
        OpenCase{"NoChipOfTheLabel", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     kernel.add_chip("gpiochip0", "other", 8);
                 },
                 HalStatus::ABSENT, "no GPIO chip is labelled board"},
        OpenCase{"NoChipAtAll", input("a", "1"), "", [](FakeKernel&) {},
                 HalStatus::ABSENT, "no GPIO chip is labelled board"},
        OpenCase{"TwoChipsOfTheLabel", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     kernel.add_chip("gpiochip3", "board", 8);
                     kernel.add_chip("gpiochip0", "board", 8);
                 },
                 HalStatus::FAILED,
                 "two chips are labelled board: gpiochip0 and gpiochip3"},
        OpenCase{"AChipNotReadable", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     kernel.add_chip("gpiochip0", "other", 8).open_error =
                         EACCES;
                 },
                 HalStatus::FAILED, "gpiochip0: EACCES"},
        OpenCase{"AnOffsetNotOnTheChip", input("a", "8"), "", board_of_8,
                 HalStatus::ABSENT,
                 "line 8 is not on the chip, which has 8 lines", "a"},
        OpenCase{"ANameNotOnTheChip", input("a", "lamp"), "", board_of_8,
                 HalStatus::ABSENT, "no line lamp on the chip", "a"},
        OpenCase{"ANameOnTwoLines", input("a", "twice"), "",
                 [](FakeKernel& kernel) {
                     FakeChip& chip = kernel.add_chip("gpiochip0", "board", 8);
                     chip.lines[1].name = "twice";
                     chip.lines[6].name = "twice";
                 },
                 HalStatus::FAILED, "two lines of the chip are named twice",
                 "a"},
        OpenCase{"ANameTooLong", input("a", "lamp"), "", board_of_8,
                 HalStatus::FAILED,
                 "a line name has more than 31 bytes, the kernel's limit", "a",
                 lengthen_line_name},
        OpenCase{"ALabelTooLong",
                 input("a", "1"),
                 "",
                 board_of_8,
                 HalStatus::FAILED,
                 "the chip label has more than 31 bytes, the kernel's limit",
                 {},
                 lengthen_chip_label},
        OpenCase{"OneLineByNameAndByOffset",
                 input("a", "line3") + input("b", "3"), "", board_of_8,
                 HalStatus::FAILED, "two points are line 3 of the chip",
                 "a, b"},
        OpenCase{"ALineInUse", input("a", "1") + input("b", "2"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.chip_model[0].lines[2].used = true;
                 },
                 HalStatus::FAILED, "a line is in use by another consumer",
                 "a, b"},
        OpenCase{"NotPermitted", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.request_error = EACCES;
                     kernel.requests_refused = 2;
                 },
                 HalStatus::FAILED,
                 "may not be requested: EACCES (the device's group or "
                 "permissions)",
                 "a"},
        // A refused debounce is retried without it (D-350); a retry refused
        // for another reason fails the open with that reason, which does
        // not blame the debounce. Two opens: attempts 0 to 3.
        OpenCase{"ARetryRefusedForAnotherReason",
                 input("a", "1", ", debounce: 10ms"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.attempt_errors = {
                         {0, ENXIO}, {1, EBUSY}, {2, ENXIO}, {3, EBUSY}};
                 },
                 HalStatus::FAILED, "a line is in use by another consumer",
                 "a"},
        // EINVAL to a debounce, to a debounce of 0, and to the request
        // without one: a setting refused, not a debounce. Attempts 0 to 5.
        OpenCase{"ASettingRefused", input("a", "1", ", debounce: 10ms"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.chip_model[0].lines[1].can_debounce = false;
                     kernel.no_debounce_error = EINVAL;
                     kernel.zero_debounce_refused = true;
                     kernel.attempt_errors = {{2, EINVAL}, {5, EINVAL}};
                 },
                 HalStatus::FAILED, "the lines' settings were refused: EINVAL",
                 "a"},
        // ENXIO without a debounce is not about debounce.
        OpenCase{"AnotherErrorWithoutADebounce", input("a", "1"), "",
                 [](FakeKernel& kernel) {
                     board_of_8(kernel);
                     kernel.request_error = ENXIO;
                     kernel.requests_refused = 2;
                 },
                 HalStatus::FAILED, "the lines could not be requested: ENXIO",
                 "a"}),
    [](const ::testing::TestParamInfo<OpenCase>& param) {
        return param.param.name;
    });

// The second of two requests refused: the first one's lines are released
// before the open returns (DI 13.5's strong guarantee).
TEST(GpioBackend, ARefusedSecondRequestReleasesTheFirst) {
    Fixture fixture(inputs(66));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.kernel.add_chip("gpiochip0", "board", 70);
    fixture.kernel.request_error = EBUSY;
    fixture.kernel.first_refused = 1;
    fixture.kernel.requests_refused = 1;
    EXPECT_EQ(fixture.open(), HalStatus::FAILED);
    EXPECT_EQ(request_sizes(fixture.kernel), std::vector<std::uint32_t>{64});
    EXPECT_TRUE(nothing_held(fixture));
    // The next try opens.
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_EQ(fixture.kernel.held_offsets(0).size(), 66U);
}

// An OK open ends the reason: a later failure with the same reason is
// recorded again.
TEST(GpioBackend, AnOpenEndsTheReason) {
    Fixture fixture(input("a", "1"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.request_error = EBUSY;
    fixture.kernel.requests_refused = 1;
    EXPECT_EQ(fixture.open(), HalStatus::FAILED);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    fixture.state.reset();
    fixture.kernel.requests_refused = 1;
    EXPECT_EQ(fixture.open(), HalStatus::FAILED);
    EXPECT_EQ(count_in(fixture.records_now(), "gpio channel not opened"), 2U);
}

// Placement (DI 13.1, 13.5; #107 slice 107-f3, D-407). Every channel opens,
// whatever its `scan` and its chip's bus: the thread follows `scan`
// (`every_cycle` taken as given, B.1 and CW-660; `auto` a helper unless the
// chip and every device above it are on the platform bus), the call bound
// follows the chip's bus, and a bus that could not be read counts as off
// the platform. The channel reads as before.
struct PlacementCase {
    const char* name;
    std::string_view channel;
    gpio::Bus chip;
    bool helper;
    driver::PlacementReason reason;
    std::int64_t call_bound_ns;
};

class GpioPlacement : public ::testing::TestWithParam<PlacementCase> {};

TEST_P(GpioPlacement, FollowsTheScanAndTheChipsBus) {
    const PlacementCase& wanted = GetParam();
    Fixture fixture(input("a", "1"), wanted.channel);
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].bus = wanted.chip;
    fixture.kernel.chip_model[0].lines[1].high = true;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const driver::HalPlacement placement =
        fixture.hal->placement(fixture.channel(), *fixture.state);
    EXPECT_EQ(placement.helper, wanted.helper);
    EXPECT_EQ(placement.reason, wanted.reason);
    EXPECT_EQ(placement.call_bound_ns, wanted.call_bound_ns);
    EXPECT_EQ(placement.bus, wanted.chip);
    HalStatus status = HalStatus::FAILED;
    EXPECT_EQ(fixture.read(status), (std::map<std::uint32_t, bool>{{0, true}}));
    EXPECT_EQ(status, HalStatus::OK);
    EXPECT_EQ(count_in(fixture.records_now(), "gpio channel not opened"), 0U);
}

constexpr std::string_view AUTO = "backend: gpio, chip: board";
constexpr std::string_view EVERY_CYCLE =
    "backend: gpio, chip: board, scan: every_cycle";
constexpr std::string_view HELPER = "backend: gpio, chip: board, scan: helper";
constexpr std::int64_t ON_BOUND = GPIO_PLATFORM_CALL_BOUND_NS;
constexpr std::int64_t OFF_BOUND = GPIO_OFF_PLATFORM_CALL_BOUND_NS;
using Reason = driver::PlacementReason;
using Bus = gpio::Bus;

INSTANTIATE_TEST_SUITE_P(
    EachScanAndBus, GpioPlacement,
    ::testing::Values(
        PlacementCase{"AutoOnThePlatform", AUTO, Bus::PLATFORM, false,
                      Reason::AUTO_PLATFORM, ON_BOUND},
        PlacementCase{"AutoOnI2c", AUTO, Bus::I2C, true,
                      Reason::AUTO_OFF_PLATFORM, OFF_BOUND},
        PlacementCase{"AutoOnSpi", AUTO, Bus::SPI, true,
                      Reason::AUTO_OFF_PLATFORM, OFF_BOUND},
        PlacementCase{"AutoOnUsb", AUTO, Bus::USB, true,
                      Reason::AUTO_OFF_PLATFORM, OFF_BOUND},
        PlacementCase{"AutoOnAnotherBus", AUTO, Bus::OTHER, true,
                      Reason::AUTO_OFF_PLATFORM, OFF_BOUND},
        PlacementCase{"AutoOnAnUnknownBus", AUTO, Bus::UNKNOWN, true,
                      Reason::AUTO_OFF_PLATFORM, OFF_BOUND},
        PlacementCase{"EveryCycleOnThePlatform", EVERY_CYCLE, Bus::PLATFORM,
                      false, Reason::SCAN_EXPLICIT, ON_BOUND},
        PlacementCase{"EveryCycleOnI2c", EVERY_CYCLE, Bus::I2C, false,
                      Reason::SCAN_EXPLICIT, OFF_BOUND},
        PlacementCase{"EveryCycleOnAnUnknownBus", EVERY_CYCLE, Bus::UNKNOWN,
                      false, Reason::SCAN_EXPLICIT, OFF_BOUND},
        PlacementCase{"HelperOnThePlatform", HELPER, Bus::PLATFORM, true,
                      Reason::HELPER_EXPLICIT, ON_BOUND},
        PlacementCase{"HelperOnSpi", HELPER, Bus::SPI, true,
                      Reason::HELPER_EXPLICIT, OFF_BOUND},
        PlacementCase{"HelperOnAnUnknownBus", HELPER, Bus::UNKNOWN, true,
                      Reason::HELPER_EXPLICIT, OFF_BOUND}),
    [](const ::testing::TestParamInfo<PlacementCase>& param) {
        return std::string(param.param.name);
    });

// The open asks the kernel for the chip's bus once; `placement` answers
// from the state, with no call of the kernel at all (13.5).
TEST(GpioBackend, APlacementAsksTheKernelNothing) {
    Fixture fixture(input("a", "1"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].bus = gpio::Bus::I2C;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    // Every call of the kernel the fake counts, the bus looks first.
    const auto calls = [&fixture] {
        return std::tuple(fixture.kernel.buses_asked,
                          fixture.kernel.requests_made.size(),
                          fixture.kernel.reads, fixture.kernel.open_chips);
    };
    const auto at_open = calls();
    EXPECT_EQ(std::get<0>(at_open), 1U);
    int helpers = 0;
    for (int each = 0; each < 3; ++each) {
        helpers += static_cast<int>(
            fixture.hal->placement(fixture.channel(), *fixture.state).helper);
    }
    EXPECT_EQ(helpers, 3);
    EXPECT_EQ(calls(), at_open);
}

// The answer is the open's until the channel is opened again: a chip seen
// on the platform bus stays on the scan thread, whatever a later look would
// say; the next open looks again.
TEST(GpioBackend, APlacementIsFixedUntilTheNextOpen) {
    Fixture fixture(input("a", "1"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    fixture.kernel.chip_model[0].bus = gpio::Bus::I2C;
    const driver::HalPlacement first =
        fixture.hal->placement(fixture.channel(), *fixture.state);
    EXPECT_FALSE(first.helper);
    EXPECT_EQ(first.reason, driver::PlacementReason::AUTO_PLATFORM);
    EXPECT_EQ(first.call_bound_ns, GPIO_PLATFORM_CALL_BOUND_NS);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    fixture.state.reset();
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const driver::HalPlacement again =
        fixture.hal->placement(fixture.channel(), *fixture.state);
    EXPECT_TRUE(again.helper);
    EXPECT_EQ(again.reason, driver::PlacementReason::AUTO_OFF_PLATFORM);
    EXPECT_EQ(again.call_bound_ns, GPIO_OFF_PLATFORM_CALL_BOUND_NS);
}

// A read that fails gives no sample at all, also when an earlier request
// of the channel was read: FAILED for EIO, GONE for ENODEV (the chip went
// away; DI 13.5, D-346).
TEST(GpioBackend, AFailedReadGivesNoSample) {
    Fixture fixture(inputs(66));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.kernel.add_chip("gpiochip0", "board", 70);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    HalStatus status = HalStatus::OK;
    fixture.kernel.get_error = EIO;
    EXPECT_TRUE(fixture.read(status).empty());
    EXPECT_EQ(status, HalStatus::FAILED);
    fixture.kernel.get_error = ENODEV;
    EXPECT_TRUE(fixture.read(status).empty());
    EXPECT_EQ(status, HalStatus::GONE);
    fixture.kernel.get_error = 0;
    EXPECT_EQ(fixture.read(status).size(), 66U);
    EXPECT_EQ(status, HalStatus::OK);
}

// The debounce in the decode, where the kernel refuses it (DI 13.1; #524,
// D-350).

constexpr std::int64_t NS_MS = 1'000'000;

// The debounce period each line of `request` asks for, by offset; lines
// without a debounce attribute are not in it.
std::map<std::uint32_t, std::uint32_t> debounce_asked(
    const gpio_v2_line_request& request) {
    std::map<std::uint32_t, std::uint32_t> out;
    for (std::uint32_t bit = 0; bit < request.num_lines; ++bit) {
        const std::uint64_t mask = std::uint64_t{1} << bit;
        for (std::uint32_t slot = 0; slot < request.config.num_attrs; ++slot) {
            const gpio_v2_line_config_attribute& attribute =
                gpio::attributes(request.config)[slot];
            if (attribute.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE &&
                (attribute.mask & mask) != 0) {
                out[gpio::offsets(request)[bit]] =
                    gpio::debounce_of(attribute.attr);
            }
        }
    }
    return out;
}

// The levels of lines 1 and 2 of the first chip set, the clock at `ms`
// after `start`, and one read; its samples by point.
std::map<std::uint32_t, bool> read_at(Fixture& fixture, std::int64_t start,
                                      std::int64_t after_ms, bool one,
                                      bool two) {
    fixture.clock.now_ns = start + after_ms * NS_MS;
    fixture.kernel.chip_model[0].lines[1].high = one;
    fixture.kernel.chip_model[0].lines[2].high = two;
    HalStatus status = HalStatus::FAILED;
    std::map<std::uint32_t, bool> out = fixture.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    return out;
}

// One record holds each of `parts`.
::testing::AssertionResult one_record_with(
    const std::vector<std::string>& records,
    const std::vector<std::string>& parts) {
    std::size_t found = 0;
    for (const std::string& line : records) {
        if (std::all_of(parts.begin(), parts.end(), [&line](const auto& part) {
                return line.find(part) != std::string::npos;
            })) {
            ++found;
        }
    }
    if (found != 1) {
        return ::testing::AssertionFailure()
               << found << " records: " << ::testing::PrintToString(records);
    }
    return ::testing::AssertionSuccess();
}

class GpioDecodeDebounce : public ::testing::TestWithParam<int> {};

// Two attempts: the first asked 20 ms of line 1, the retry 0 of it.
::testing::AssertionResult retried_with_zero(const FakeKernel& kernel) {
    using Asked = std::map<std::uint32_t, std::uint32_t>;
    if (kernel.attempts_made.size() != 2 ||
        debounce_asked(kernel.attempts_made[0]) != Asked{{1, 20'000}} ||
        debounce_asked(kernel.attempts_made[1]) != Asked{{1, 0}}) {
        return ::testing::AssertionFailure()
               << kernel.attempts_made.size() << " attempts";
    }
    return ::testing::AssertionSuccess();
}

// The one NOTICE of point `a` debounced in the decode for `errno_name`,
// whole, and no other record of the debounce or of a failed open.
::testing::AssertionResult only_the_decode_record(
    const std::vector<std::string>& records, const std::string& errno_name) {
    const ::testing::AssertionResult whole = one_record_with(
        records, {"5|gpio debounce in the decode|",
                  "|MESSAGE_ID=io-gpio-debounce-in-decode|", "|CHANNEL=c1|",
                  "|POINTS=a|", "|REASON=" + errno_name + "|", "|PERIOD=20ms|",
                  "|SCAN_PERIOD=10ms"});
    if (!whole) {
        return whole;
    }
    if (count_in(records, "io-gpio-debounce-in-decode") != 1 ||
        count_in(records, "NOTE=") != 0 ||
        count_in(records, "gpio channel not opened") != 0) {
        return ::testing::AssertionFailure()
               << ::testing::PrintToString(records);
    }
    return ::testing::AssertionSuccess();
}

// ENXIO (no interrupt for the kernel's own debounce) or EINVAL: the
// request is made again with a debounce of 0 on the line, the open is OK,
// and one NOTICE says so, not one per reopen.
TEST_P(GpioDecodeDebounce, ARefusedDebounceIsDoneInTheDecode) {
    Fixture fixture(input("a", "1", ", debounce: 20ms") + input("b", "2"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = false;
    fixture.kernel.no_debounce_error = GetParam();
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_TRUE(retried_with_zero(fixture.kernel));
    EXPECT_EQ(fixture.kernel.held_offsets(0), (std::set<std::uint32_t>{1, 2}));
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    fixture.state.reset();
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_TRUE(only_the_decode_record(
        fixture.records_now(), GetParam() == ENXIO ? "ENXIO" : "EINVAL"));
}

INSTANTIATE_TEST_SUITE_P(Errors, GpioDecodeDebounce,
                         ::testing::Values(ENXIO, EINVAL),
                         [](const ::testing::TestParamInfo<int>& param) {
                             return param.param == ENXIO
                                        ? std::string("ENXIO")
                                        : std::string("EINVAL");
                         });

// The kernel sets the debounce of a request's lines in turn and may refuse
// it at a later line, after an earlier one's controller took its debounce;
// closing the refused request does not undo it. The retry asks a debounce of
// 0 of every debounced line of the request, which clears it (the
// committee's change (d) on #524).
TEST(GpioBackend, ARetryClearsADebounceLeftOnTheController) {
    Fixture fixture(input("a", "1", ", debounce: 10ms") +
                    input("b", "2", ", debounce: 10ms"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[2].can_debounce = false;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    ASSERT_EQ(fixture.kernel.attempts_made.size(), 2U);
    EXPECT_EQ(debounce_asked(fixture.kernel.attempts_made[1]),
              (std::map<std::uint32_t, std::uint32_t>{{1, 0}, {2, 0}}));
    EXPECT_TRUE(fixture.kernel.controller_debounce.empty());
    EXPECT_TRUE(
        one_record_with(fixture.records_now(),
                        {"|POINTS=a, b|", "|REASON=ENXIO|", "|PERIOD=10ms|"}));
}

// EINVAL to the debounce of 0 too: the request once more with no debounce
// attribute, and the record says so.
TEST(GpioBackend, ADebounceOfZeroRefusedIsAskedWithNone) {
    Fixture fixture(input("a", "1", ", debounce: 10ms, bias: pull_up") +
                    input("b", "2"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = false;
    fixture.kernel.no_debounce_error = EINVAL;
    fixture.kernel.zero_debounce_refused = true;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    ASSERT_EQ(fixture.kernel.attempts_made.size(), 3U);
    const gpio_v2_line_request& last = fixture.kernel.attempts_made[2];
    EXPECT_TRUE(debounce_asked(last).empty());
    // The flags of the lines are as asked the first time.
    EXPECT_EQ(settings_of(fixture.kernel, 3)[1].first,
              GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    EXPECT_EQ(settings_of(fixture.kernel, 3)[2].first, GPIO_V2_LINE_FLAG_INPUT);
    EXPECT_TRUE(one_record_with(
        fixture.records_now(),
        {"|POINTS=a|",
         "|REASON=EINVAL; a debounce of 0 refused too (EINVAL): asked with "
         "none|"}));
}

// The record gives each point's duration when they differ, the scan period
// of the file, and a note when a duration is shorter than it (the
// committee's Q6).
TEST(GpioBackend, TheRecordGivesEachDurationAndANoteBelowTheScanPeriod) {
    Fixture fixture(
        Tree{test::io_tree(CHANNEL, input("a", "1", ", debounce: 5ms") +
                                        input("b", "2", ", debounce: 60ms"))},
        50 * NS_MS);
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = false;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_TRUE(one_record_with(
        fixture.records_now(),
        {"|POINTS=a, b|", "|PERIOD=a 5ms, b 60ms|", "|SCAN_PERIOD=50ms|",
         "|NOTE=a debounce shorter than the scan period: bounces shorter "
         "than the scan period are not seen"}));
}

// A line the kernel debounces is read as the kernel gives it: no second
// debounce here, and no record.
TEST(GpioBackend, ALineTheKernelDebouncesIsReadAsItIs) {
    Fixture fixture(input("a", "1", ", debounce: 20ms"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    EXPECT_EQ(fixture.kernel.attempts_made.size(), 1U);
    const std::int64_t start = fixture.clock.now_ns;
    EXPECT_EQ(read_at(fixture, start, 0, false, false),
              (std::map<std::uint32_t, bool>{{0, false}}));
    EXPECT_EQ(read_at(fixture, start, 0, true, false),
              (std::map<std::uint32_t, bool>{{0, true}}));
    EXPECT_EQ(count_in(fixture.records_now(), "debounce"), 0U);
}

// A line debounced in the decode: a bounce at each 10 ms read never gets
// through a 20 ms debounce; a level held from its first sample is taken at
// 20 ms after it, not 1 ns before. A line without a debounce beside it
// changes at once.
TEST(GpioBackend, ABouncingLineIsFilteredAtItsDuration) {
    Fixture fixture(input("a", "1", ", debounce: 20ms") + input("b", "2"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = false;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const std::int64_t start = fixture.clock.now_ns;
    using Levels = std::map<std::uint32_t, bool>;
    EXPECT_EQ(read_at(fixture, start, 0, false, false),
              (Levels{{0, false}, {1, false}}));
    EXPECT_EQ(read_at(fixture, start, 10, true, true),
              (Levels{{0, false}, {1, true}}));
    EXPECT_EQ(read_at(fixture, start, 20, false, false),
              (Levels{{0, false}, {1, false}}));
    EXPECT_EQ(read_at(fixture, start, 30, true, false),
              (Levels{{0, false}, {1, false}}));
    EXPECT_EQ(read_at(fixture, start, 40, true, false),
              (Levels{{0, false}, {1, false}}));
    fixture.clock.now_ns = start + 50 * NS_MS - 1;
    HalStatus status = HalStatus::FAILED;
    EXPECT_EQ(fixture.read(status), (Levels{{0, false}, {1, false}}));
    EXPECT_EQ(read_at(fixture, start, 50, true, false),
              (Levels{{0, true}, {1, false}}));
}

// A failed read drops the pending change: the next good sample is taken at
// once, not debounced against the level before the failure (the
// committee's Q4).
TEST(GpioBackend, AFailedReadStartsTheDecodeDebounceAgain) {
    Fixture fixture(input("a", "1", ", debounce: 20ms"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = false;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const std::int64_t start = fixture.clock.now_ns;
    using Levels = std::map<std::uint32_t, bool>;
    EXPECT_EQ(read_at(fixture, start, 0, false, false), (Levels{{0, false}}));
    EXPECT_EQ(read_at(fixture, start, 10, true, false), (Levels{{0, false}}));
    fixture.kernel.get_error = EIO;
    HalStatus status = HalStatus::OK;
    EXPECT_TRUE(fixture.read(status).empty());
    EXPECT_EQ(status, HalStatus::FAILED);
    fixture.kernel.get_error = 0;
    EXPECT_EQ(read_at(fixture, start, 15, true, false), (Levels{{0, true}}));
    // And from there debounced again.
    EXPECT_EQ(read_at(fixture, start, 25, false, false), (Levels{{0, true}}));
}

// A clock that counts its reads.
class CountingClock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        ++reads;
        return now_ns;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        ++reads;
        return now_ns;
    }
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's clock
    std::int64_t now_ns = 1'000'000'000;
    mutable std::size_t reads = 0;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)
};

// The clock is read once per read, and only on a channel with a line
// debounced in the decode (the committee's condition).
// The clock's reads over three reads of a channel whose line 1 asks a
// debounce, with the kernel refusing it (`decode`) or granting it; nullopt
// if the channel did not open or a read failed.
std::optional<std::size_t> clock_reads(bool decode) {
    CountingClock clock;  // outlives the HAL that borrows it
    Fixture fixture(input("a", "1", ", debounce: 20ms") + input("b", "2"));
    fixture.hal = std::make_unique<IoHal>(clock, nullptr, sim::SimWriter::IO,
                                          &fixture.kernel);
    board_of_8(fixture.kernel);
    fixture.kernel.chip_model[0].lines[1].can_debounce = !decode;
    if (!fixture.compiled.status.ok() || fixture.open() != HalStatus::OK) {
        return std::nullopt;
    }
    clock.reads = 0;
    for (int each = 0; each < 3; ++each) {
        HalStatus status = HalStatus::FAILED;
        if (fixture.read(status).size() != 2 || status != HalStatus::OK) {
            return std::nullopt;
        }
    }
    return clock.reads;
}

TEST(GpioBackend, TheClockIsReadOncePerReadAndOnlyForTheDecode) {
    EXPECT_EQ(clock_reads(false), std::optional<std::size_t>{0});
    EXPECT_EQ(clock_reads(true), std::optional<std::size_t>{3});
}

// A chip unplugged after the open: its reads are GONE; once the channel is
// closed, an open finds no chip with the label (ABSENT), two of them
// (FAILED), and finds it again when it is back alone, under another number,
// by its label (DI 13.5; D-346).
TEST(GpioBackend, AChipUnpluggedIsGoneThenFoundAgainByItsLabel) {
    Fixture fixture(input("a", "1"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    fixture.kernel.add_chip("gpiochip0", "board", 8);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    fixture.kernel.get_error = ENODEV;  // unplugged
    HalStatus status = HalStatus::OK;
    EXPECT_TRUE(fixture.read(status).empty());
    EXPECT_EQ(status, HalStatus::GONE);
    fixture.hal->close_channel(fixture.channel(), *fixture.state);
    fixture.state.reset();
    EXPECT_TRUE(nothing_held(fixture));
    fixture.kernel.chip_model.clear();
    fixture.kernel.get_error = 0;
    EXPECT_EQ(fixture.open(), HalStatus::ABSENT);
    // Two chips of the label: FAILED, as at a first open.
    fixture.kernel.add_chip("gpiochip3", "board", 8);
    fixture.kernel.add_chip("gpiochip5", "board", 8);
    EXPECT_EQ(fixture.open(), HalStatus::FAILED);
    EXPECT_TRUE(nothing_held(fixture));
    fixture.kernel.chip_model.clear();
    // Back alone, as another number.
    fixture.kernel.add_chip("gpiochip3", "board", 8).lines[1].high = true;
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const auto samples = fixture.read(status);
    EXPECT_EQ(status, HalStatus::OK);
    ASSERT_EQ(samples.size(), 1U);
}

// A `gpio` channel has no output in this build: a write reaches nothing.
TEST(GpioBackend, AWriteIsRefused) {
    Fixture fixture(input("a", "1"));
    ASSERT_TRUE(fixture.compiled.status.ok()) << fixture.compiled.errors;
    board_of_8(fixture.kernel);
    ASSERT_EQ(fixture.open(), HalStatus::OK);
    const std::array<HalWrite, 1> writes{HalWrite{.point = 0}};
    std::array<HalWriteResult, 1> results{};
    EXPECT_EQ(fixture.hal->write_outputs(fixture.channel(), *fixture.state,
                                         writes, results),
              HalStatus::FAILED);
    EXPECT_EQ(fixture.hal->set_safe_state(fixture.channel(), *fixture.state,
                                          writes, results),
              HalStatus::FAILED);
}

// A `gpio` channel with an output is not run until the outputs come with
// their fail-safe rules (107-c2b; D-345): compiled, no line requested.
TEST(GpioBackend, AChannelWithAnOutputIsNotRun) {
    const IoCompiled compiled = compile_io(test::io_tree(
        CHANNEL,
        input("a", "1") +
            "          - { name: lamp, access: rw, storage: volatile, "
            "address: { line: 2, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    EXPECT_NE(compiled.config.channels.at(0).not_run.find(
                  "the gpio backend has no outputs in this build yet"),
              std::string::npos)
        << compiled.config.channels.at(0).not_run;
    // A disabled channel is not run whatever it holds: no reason is kept.
    const IoCompiled disabled = compile_io(test::io_tree(
        "backend: gpio, chip: board, enabled: false",
        "          - { name: lamp, access: rw, storage: volatile, "
        "address: { line: 2, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"));
    ASSERT_TRUE(disabled.status.ok()) << disabled.errors;
    EXPECT_TRUE(disabled.config.channels.at(0).not_run.empty());
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
