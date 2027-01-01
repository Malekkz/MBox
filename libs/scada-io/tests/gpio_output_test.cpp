// The `gpio` backend's outputs (driver interface contract 13.4 and 13.5;
// configuration schemas contract annex B; #107 slice 107-g3, D-411), on a
// kernel the test makes up (`gpio_fake_kernel.h`): each output line in a
// request of its own, the level an open gives it in the request itself, a
// held line kept at the level found, the writes of the cycle and what each
// error of the kernel makes of them. Levels here are the line's own, before
// `active_low`. The tests call the HAL; the processes are tested on gpio-sim
// (`IoGpioSimOutputs`).

#include "gpio_fake_kernel.h"
#include "gpio_fixture.h"
#include "gpio_uapi.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "simulator.h"

#include <gtest/gtest.h>
#include <linux/gpio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using driver::LineLevel;
using driver::OpenKind;
using test::FakeEvent;
using test::FakeLine;
using test::Fixture;
using test::input;
using Kind = test::FakeEvent::Kind;

// A point `name` that is the output `line`, with `at_start` and `more` of
// its keys.
std::string output(std::string_view name, std::string_view line,
                   std::string_view at_start, std::string_view more = {}) {
    std::string text = "          - { name: ";
    text.append(name)
        .append(", access: rw, storage: volatile, address: { line: ")
        .append(line)
        .append(", direction: output, at_start: ")
        .append(at_start)
        .append(more)
        .append(" } }\n");
    return text;
}

// The output of the point `name`, with its `safe_state`.
std::string drives(std::string_view name, std::string_view safe_state) {
    std::string text = "  - { name: ";
    text.append(name)
        .append("_cmd, area: a, safe_state: ")
        .append(safe_state)
        .append(", kind: single, target: d1.")
        .append(name)
        .append(", no_feedback: true }\n");
    return text;
}

// `points` and `outputs` compiled on a board of 8 lines, whose line 0 is
// an input `button`.
struct Board : Fixture {
    Board(const std::string& points, const std::string& outputs)
        : Fixture(input("button", "0") + points, test::GPIO_CHANNEL, outputs) {
        kernel.add_chip("gpiochip0", "board", 8);
    }
    [[nodiscard]] FakeLine& line(std::uint32_t offset) const {
        return kernel.chip_model.at(0).lines.at(offset);
    }
    // What happened to line `offset`, in order.
    [[nodiscard]] std::vector<FakeEvent> happened(std::uint32_t offset) const {
        std::vector<FakeEvent> out;
        std::copy_if(
            kernel.events.begin(), kernel.events.end(), std::back_inserter(out),
            [offset](const FakeEvent& each) { return each.offset == offset; });
        return out;
    }
    // The writes `levels` (by point) through one call of the HAL.
    struct Written {
        HalStatus status = HalStatus::FAILED;
        std::vector<HalWriteResult> results;
    };
    [[nodiscard]] Written write(const std::map<std::uint32_t, bool>& levels,
                                bool safe = false) const {
        std::vector<HalWrite> writes;
        writes.reserve(levels.size());
        for (const auto& [point, high] : levels) {
            writes.push_back(
                HalWrite{.point = point, .value = driver::raw_bool(high)});
        }
        Written out;
        out.results.assign(writes.size(), HalWriteResult::UNKNOWN);
        out.status =
            safe ? hal->set_safe_state(channel(), *state, writes, out.results)
                 : hal->write_outputs(channel(), *state, writes, out.results);
        return out;
    }
};

FakeEvent event(Kind kind, std::uint32_t offset,
                std::optional<bool> driven = std::nullopt) {
    return FakeEvent{.kind = kind, .offset = offset, .driven = driven};
}

// The levels the last open found, by point.
std::vector<LineLevel> found(const Board& board) {
    std::vector<LineLevel> out(3, LineLevel::HIGH);
    board.hal->found_levels(board.channel(), *board.state, out);
    return out;
}

// --- The open --------------------------------------------------------------

// `at_start: safe`: requested as an output at its safe state by the one
// request, with nothing done to the line after it.
TEST(GpioOutputOpen, ASafeOutputIsRequestedAtItsSafeState) {
    Board board(output("lamp", "1", "safe") + output("horn", "2", "safe"),
                drives("lamp", "off") + drives("horn", "on"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.line(1).output = true;
    board.line(1).driven = true;
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_EQ(board.happened(1), std::vector{event(Kind::REQUESTED, 1, false)});
    EXPECT_EQ(board.happened(2), std::vector{event(Kind::REQUESTED, 2, true)});
    EXPECT_EQ(board.kernel.reads, 0U);
}

// The value is the output's, the level the line's: `active_low` is the
// kernel's to apply, at the open and at a write.
TEST(GpioOutputOpen, ActiveLowTurnsTheLevel) {
    Board board(output("lamp", "1", "safe", ", active_low: true"),
                drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_TRUE(board.line(1).driven);
    EXPECT_EQ(board.write({{1, true}}).status, HalStatus::OK);
    EXPECT_FALSE(board.line(1).driven);
}

// The same `active_low` output, `safe_state: off`, on both backends: each
// drives the line to the level that is off, high, at the open and by a
// fail-safe write. The rule of the level is shared (`level_at_start`); the
// simulator inverts it itself and the kernel does for `gpio`, so that an
// inversion in the shared rule would switch one of them on (#664, D-411).
class ActiveLowOnBoth : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(board_.compiled.status.ok()) << board_.compiled.errors;
        ASSERT_TRUE(simulated_.compiled.status.ok())
            << simulated_.compiled.errors;
        ASSERT_EQ(board_.open(), HalStatus::OK);
        ASSERT_EQ(simulated_.open(), HalStatus::OK);
    }
    void write_safe(bool high) {
        const std::array<HalWrite, 1> writes{
            HalWrite{.point = 1, .value = driver::raw_bool(high)}};
        std::array<HalWriteResult, 1> results{};
        ASSERT_EQ(simulated_.hal->set_safe_state(
                      simulated_.channel(), *simulated_.state, writes, results),
                  HalStatus::OK);
        ASSERT_EQ(board_.write({{1, high}}, true).status, HalStatus::OK);
    }
    void expect_wire(bool high) const {
        EXPECT_EQ(board_.line(1).driven, high);
        EXPECT_EQ(detail::simulator_level(*simulated_.state, 1), high);
    }

private:
    std::string lamp_ = output("lamp", "1", "safe", ", active_low: true");
    std::string off_ = drives("lamp", "off");
    Board board_{lamp_, off_};
    Fixture simulated_{input("button", "0") + lamp_, "backend: simulator",
                       off_};
};
TEST_F(ActiveLowOnBoth, OffIsTheSameLevelOnTheWire) {
    expect_wire(true);
    write_safe(true);
    expect_wire(false);
    write_safe(false);
    expect_wire(true);
}

// `hold`: the line as it is found, then an output at that same level, never
// another on the way.
struct Held {
    std::string_view name;
    std::string_view more;
    bool output = false;  // the line's direction before
    bool high = false;    // its level before
};
std::ostream& operator<<(std::ostream& out, const Held& held) {
    return out << held.name;
}
class GpioOutputHold : public ::testing::TestWithParam<Held> {};

TEST_P(GpioOutputHold, TheLineStaysAtTheLevelFound) {
    const Held& held = GetParam();
    Board board(output("lamp", "1", "hold", held.more), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    const bool active_low = !held.more.empty();
    board.line(1).output = held.output;
    board.line(1).driven = held.high;
    board.line(1).high = held.high != active_low;
    ASSERT_EQ(board.open(), HalStatus::OK);
    const FakeEvent requested = held.output
                                    ? event(Kind::REQUESTED, 1, held.high)
                                    : event(Kind::REQUESTED, 1, std::nullopt);
    EXPECT_EQ(board.happened(1),
              (std::vector{requested, event(Kind::CONFIGURED, 1, held.high)}));
    // As a write sees it, `active_low` applied (D-411).
    std::vector<LineLevel> levels(2, LineLevel::NOT_KNOWN);
    board.hal->found_levels(board.channel(), *board.state, levels);
    EXPECT_EQ(levels, (std::vector{LineLevel::NOT_KNOWN,
                                   held.high != active_low ? LineLevel::HIGH
                                                           : LineLevel::LOW}));
    // The configuration in place says all of the line's settings again.
    std::uint64_t flags = 0;
    std::uint32_t debounce = 0;
    ASSERT_TRUE(board.kernel.settings_of(0, 1, flags, debounce));
    EXPECT_EQ(flags, GPIO_V2_LINE_FLAG_OUTPUT |
                         (active_low ? GPIO_V2_LINE_FLAG_ACTIVE_LOW : 0));
}

// Only a line held as it was has a level found: not one that the open gave
// its level, nor an input.
TEST(GpioOutputOpen, OnlyAHeldLineHasALevelFound) {
    Board board(output("lamp", "1", "safe") + output("horn", "2", "hold"),
                drives("lamp", "on") + drives("horn", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.line(2).output = true;
    board.line(2).driven = true;
    board.line(2).high = true;
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_EQ(found(board),
              (std::vector{LineLevel::NOT_KNOWN, LineLevel::NOT_KNOWN,
                           LineLevel::HIGH}));
    // At a REOPEN both have a safe value, so neither is held.
    board.hal->close_channel(board.channel(), *board.state);
    board.state.reset();
    ASSERT_EQ(board.open(OpenKind::REOPEN), HalStatus::OK);
    EXPECT_EQ(found(board), std::vector(3, LineLevel::NOT_KNOWN));
}

// The stop step's NOT_REQUESTED (13.4; D-411): nothing is done to the line,
// which may not even be there, and its neighbour is opened and written.
TEST(GpioOutputOpen, AnOutputNotRequestedIsNotTouched) {
    Board board(output("lamp", "1", "safe") + output("horn", "gone", "safe"),
                drives("lamp", "off") + drives("horn", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    driver::CompiledDevice& device =
        board.compiled.config.channels.at(0).devices.at(0);
    device.outputs.at(1).fail_safe.at_start = driver::AtStart::NOT_REQUESTED;
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_EQ(board.kernel.events.size(), 2U);  // the button and the lamp
    const Board::Written written = board.write({{1, true}, {2, true}}, true);
    EXPECT_EQ(written.status, HalStatus::OK);
    EXPECT_EQ(written.results,
              (std::vector{HalWriteResult::OK, HalWriteResult::REFUSED}));
}

INSTANTIATE_TEST_SUITE_P(
    Lines, GpioOutputHold,
    ::testing::Values(Held{.name = "an_output_high",
                           .more = {},
                           .output = true,
                           .high = true},
                      Held{.name = "an_output_low", .more = {}, .output = true},
                      Held{.name = "an_input_high", .more = {}, .high = true},
                      Held{.name = "an_input_low", .more = {}},
                      Held{.name = "active_low_high",
                           .more = ", active_low: true",
                           .output = true,
                           .high = true},
                      Held{.name = "active_low_low",
                           .more = ", active_low: true",
                           .output = true}),
    [](const auto& each) { return std::string(each.param.name); });

// The kernel refuses a bias of a line without a direction: a held line gets
// its bias with its direction, a safe one in its request.
TEST(GpioOutputOpen, TheBiasComesWithTheDirection) {
    Board board(output("lamp", "1", "hold", ", bias: pull_up") +
                    output("horn", "2", "safe", ", bias: pull_down"),
                drives("lamp", "off") + drives("horn", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    ASSERT_EQ(board.open(), HalStatus::OK);
    std::uint64_t flags = 0;
    std::uint32_t debounce = 0;
    ASSERT_TRUE(board.kernel.settings_of(0, 1, flags, debounce));
    EXPECT_EQ(flags, GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    ASSERT_TRUE(board.kernel.settings_of(0, 2, flags, debounce));
    EXPECT_EQ(flags,
              GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN);
}

// A REOPEN requests every output with a safe state at it, `at_start: hold`
// too, and never at the level written last (D-351).
TEST(GpioOutputOpen, AReopenRequestsTheSafeState) {
    Board board(output("lamp", "1", "hold"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    driver::CompiledOutput& lamp =
        board.compiled.config.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = driver::AtStart::LEVEL;
    lamp.fail_safe.start_level = driver::raw_bool(true);
    ASSERT_EQ(board.open(OpenKind::REOPEN), HalStatus::OK);
    EXPECT_EQ(board.happened(1), std::vector{event(Kind::REQUESTED, 1, false)});
}

// An output with no safe value to go to is reopened as it is found, never at
// a level this process wrote before: the device may be a new one (D-351).
TEST(GpioOutputOpen, AReopenNeverUsesTheLevelGiven) {
    Board board(output("lamp", "1", "hold"), drives("lamp", "hold"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    driver::CompiledOutput& lamp =
        board.compiled.config.channels.at(0).devices.at(0).outputs.at(0);
    ASSERT_FALSE(lamp.fail_safe.safe.has_value());
    lamp.fail_safe.at_start = driver::AtStart::LEVEL;
    lamp.fail_safe.start_level = driver::raw_bool(true);
    ASSERT_EQ(board.open(OpenKind::REOPEN), HalStatus::OK);
    EXPECT_EQ(board.happened(1),
              (std::vector{event(Kind::REQUESTED, 1),
                           event(Kind::CONFIGURED, 1, false)}));
}

// LEVEL, the open after a generation change: the level given, in the
// request (D-355).
TEST(GpioOutputOpen, ALevelGivenIsInTheRequest) {
    Board board(output("lamp", "1", "hold"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    driver::CompiledOutput& lamp =
        board.compiled.config.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = driver::AtStart::LEVEL;
    lamp.fail_safe.start_level = driver::raw_bool(true);
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_EQ(board.happened(1), std::vector{event(Kind::REQUESTED, 1, true)});
}

// Each output line alone in its request, the inputs together in theirs
// (DI 13.5; D-355).
TEST(GpioOutputOpen, EachOutputHasARequestOfItsOwn) {
    Board board(output("lamp", "1", "safe") + input("door", "2") +
                    output("horn", "line3", "hold"),
                drives("lamp", "off") + drives("horn", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    ASSERT_EQ(board.open(), HalStatus::OK);
    std::multiset<std::set<std::uint32_t>> held;
    for (const auto& [descriptor, live] : board.kernel.live) {
        const auto lines =
            gpio::offsets(live.request).first(live.request.num_lines);
        held.emplace(lines.begin(), lines.end());
    }
    EXPECT_EQ(held, (std::multiset<std::set<std::uint32_t>>{{0, 2}, {1}, {3}}));
    EXPECT_EQ(board.kernel.open_chips, 0) << "the chip is closed after";
    board.hal->close_channel(board.channel(), *board.state);
    EXPECT_TRUE(board.kernel.live.empty()) << "every line is released";
}

// Whether `board` logged one record, which has `reason`. Its logger is gone
// afterwards.
::testing::AssertionResult refused_as(Board& board, std::string_view reason) {
    const std::vector<std::string> records = board.records_now();
    if (records.size() == 1 &&
        records.front().find(reason) != std::string::npos) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << records.size() << " records: "
           << (records.empty() ? std::string() : records.front());
}

// An output and an input that are one line of the chip, one by its name,
// which the compile cannot see (D-345).
TEST(GpioOutputOpen, AnOutputAndAnInputOnOneLineFail) {
    Board board(output("lamp", "line0", "safe"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    EXPECT_EQ(board.open(), HalStatus::FAILED);
    EXPECT_TRUE(board.kernel.events.empty());
    EXPECT_TRUE(refused_as(board, "two points are line 0 of the chip"));
}

// And two outputs.
TEST(GpioOutputOpen, TwoOutputsOnOneLineFail) {
    Board board(output("lamp", "1", "safe") + output("horn", "line1", "safe"),
                drives("lamp", "off") + drives("horn", "on"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    EXPECT_EQ(board.open(), HalStatus::FAILED);
    EXPECT_TRUE(board.kernel.events.empty());
    EXPECT_TRUE(refused_as(board, "two points are line 1 of the chip"));
}

// A line of a disabled device is not requested, and a write to it is
// refused (3.5; D-334).
TEST(GpioOutputOpen, ADisabledDevicesOutputIsLeftAlone) {
    Board board(output("lamp", "1", "safe"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.compiled.config.channels.at(0).devices.at(0).enabled = false;
    ASSERT_EQ(board.open(), HalStatus::OK);
    EXPECT_TRUE(board.kernel.events.empty());
    const Board::Written written = board.write({{1, true}});
    EXPECT_EQ(written.status, HalStatus::OK);
    EXPECT_EQ(written.results, std::vector{HalWriteResult::REFUSED});
}

// Whether every line was released and no chip is open.
::testing::AssertionResult nothing_held(const Board& board) {
    if (board.state != nullptr) {
        return ::testing::AssertionFailure() << "a state was given";
    }
    if (!board.kernel.live.empty() || board.kernel.open_chips != 0) {
        return ::testing::AssertionFailure()
               << board.kernel.live.size() << " requests, "
               << board.kernel.open_chips << " chips held";
    }
    return ::testing::AssertionSuccess();
}

// An open that fails at any request releases what it holds; the inputs and
// the held outputs are asked first, so that a refusal there drives no
// line (D-411).
class GpioOutputRefused : public ::testing::TestWithParam<std::size_t> {};

TEST_P(GpioOutputRefused, EveryLineIsReleased) {
    // The attempts: the input, `horn` held, `lamp` driven.
    const std::size_t refused = GetParam();
    Board board(output("lamp", "1", "safe") + output("horn", "2", "hold"),
                drives("lamp", "on") + drives("horn", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.kernel.attempt_errors[refused] = EBUSY;
    EXPECT_EQ(board.open(), HalStatus::FAILED);
    EXPECT_TRUE(nothing_held(board));
    EXPECT_TRUE(board.happened(1).empty()) << "the driven line came last";
    EXPECT_EQ(board.kernel.attempts_made.size(), refused + 1);
}

INSTANTIATE_TEST_SUITE_P(Attempts, GpioOutputRefused,
                         ::testing::Range(std::size_t{0}, std::size_t{3}));

// The same for the read and the configuration of a held line, with the
// kernel's reason and the output's point in the record.
class GpioOutputHoldFails : public ::testing::TestWithParam<bool> {};

TEST_P(GpioOutputHoldFails, TheLineIsReleasedAndTheReasonRecorded) {
    const bool at_the_read = GetParam();
    Board board(output("lamp", "1", "hold"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    (at_the_read ? board.kernel.get_error : board.line(1).config_error) = EIO;
    EXPECT_EQ(board.open(), HalStatus::FAILED);
    EXPECT_TRUE(nothing_held(board));
    const std::vector<std::string> records = board.records_now();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_NE(records[0].find("EIO|POINTS=lamp"), std::string::npos)
        << records[0];
}

INSTANTIATE_TEST_SUITE_P(Calls, GpioOutputHoldFails, ::testing::Bool(),
                         [](const auto& each) {
                             return each.param ? "the_read" : "the_config";
                         });

// The chip unplugged between the request and the read is absent, not a
// failure of the unit (13.5).
TEST(GpioOutputOpen, AChipThatGoesDuringTheOpenIsAbsent) {
    Board board(output("lamp", "1", "hold"), drives("lamp", "off"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.kernel.get_error = ENODEV;
    EXPECT_EQ(board.open(), HalStatus::ABSENT);
    EXPECT_TRUE(nothing_held(board));
}

// --- The writes ------------------------------------------------------------

// Three outputs, points 1 to 3 on lines 1 to 3, open and low.
class GpioOutputWrite : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(board().compiled.status.ok()) << board().compiled.errors;
        ASSERT_EQ(board().open(), HalStatus::OK);
        board().kernel.events.clear();
    }
    [[nodiscard]] Board& board() { return board_; }
    // All three high, through the call the parameter names.
    [[nodiscard]] Board::Written all_high() {
        return board().write({{1, true}, {2, true}, {3, true}}, GetParam());
    }
    [[nodiscard]] std::vector<bool> levels() {
        return {board().line(1).driven, board().line(2).driven,
                board().line(3).driven};
    }

private:
    Board board_{output("a", "1", "safe") + output("b", "2", "safe") +
                     output("c", "3", "safe"),
                 drives("a", "off") + drives("b", "off") + drives("c", "off")};
};

TEST_P(GpioOutputWrite, EachWriteSetsItsLineInOrder) {
    const Board::Written written = all_high();
    EXPECT_EQ(written.status, HalStatus::OK);
    EXPECT_EQ(written.results, std::vector(3, HalWriteResult::OK));
    EXPECT_EQ(board().kernel.events,
              (std::vector{event(Kind::SET, 1, true), event(Kind::SET, 2, true),
                           event(Kind::SET, 3, true)}));
    EXPECT_EQ(board().write({{2, false}}, GetParam()).status, HalStatus::OK);
    EXPECT_EQ(levels(), (std::vector{true, false, true}));
}

// The chip unplugged: GONE, the writes before keep their OK, the one that
// met it and the rest did not go (D-351), and no other is tried.
TEST_P(GpioOutputWrite, AChipUnpluggedIsGone) {
    for (std::uint32_t gone = 1; gone <= 3; ++gone) {
        for (std::uint32_t line = 1; line <= 3; ++line) {
            board().line(line).set_error = line >= gone ? ENODEV : 0;
        }
        board().kernel.sets = 0;
        const Board::Written written = all_high();
        EXPECT_EQ(written.status, HalStatus::GONE);
        std::vector<HalWriteResult> expected(3, HalWriteResult::NOT_WRITTEN);
        std::fill_n(expected.begin(), gone - 1, HalWriteResult::OK);
        EXPECT_EQ(written.results, expected) << "gone at line " << gone;
        EXPECT_EQ(board().kernel.sets, gone);
    }
}

// Any other error is its line's alone, at each place of a call, and every
// other line is written: REFUSED where the kernel says it did not touch the
// line, else UNKNOWN, which fails the call (D-411; D-344).
struct WriteError {
    int error;
    HalWriteResult result;
    HalStatus status;
};

TEST_P(GpioOutputWrite, AnErrorIsItsLinesAlone) {
    constexpr std::array ERRORS{
        WriteError{EPERM, HalWriteResult::REFUSED, HalStatus::OK},
        WriteError{EINVAL, HalWriteResult::REFUSED, HalStatus::OK},
        WriteError{EBUSY, HalWriteResult::REFUSED, HalStatus::OK},
        WriteError{EIO, HalWriteResult::UNKNOWN, HalStatus::FAILED},
        WriteError{ENOMEM, HalWriteResult::UNKNOWN, HalStatus::FAILED}};
    // Each error at each of the three lines.
    for (std::size_t each = 0; each < 3 * ERRORS.size(); ++each) {
        const WriteError& error = ERRORS.at(each / 3);
        const std::size_t bad = each % 3;
        FakeLine& line = board().line(static_cast<std::uint32_t>(bad + 1));
        board().kernel.events.clear();
        line.set_error = error.error;
        const Board::Written written = all_high();
        line.set_error = 0;
        std::vector expected(3, HalWriteResult::OK);
        expected.at(bad) = error.result;
        EXPECT_EQ(written.results, expected) << error.error << " at " << bad;
        EXPECT_EQ(written.status, error.status) << error.error;
        EXPECT_EQ(board().kernel.events.size(), 2U) << "the others went";
    }
}

// Two lines fail, one of each class: the call fails for the one not known.
TEST_P(GpioOutputWrite, OneLineNotKnownFailsTheCall) {
    board().line(1).set_error = EIO;
    board().line(3).set_error = EPERM;
    const Board::Written written = all_high();
    EXPECT_EQ(written.status, HalStatus::FAILED);
    EXPECT_EQ(written.results,
              (std::vector{HalWriteResult::UNKNOWN, HalWriteResult::OK,
                           HalWriteResult::REFUSED}));
}

INSTANTIATE_TEST_SUITE_P(Calls, GpioOutputWrite, ::testing::Bool(),
                         [](const auto& each) {
                             return each.param ? "set_safe_state"
                                               : "write_outputs";
                         });

// The inputs of a channel with outputs are read as before, and no sample is
// given for an output.
TEST(GpioOutput, TheInputsAreReadBesideTheOutputs) {
    Board board(output("lamp", "1", "safe") + input("door", "2"),
                drives("lamp", "on"));
    ASSERT_TRUE(board.compiled.status.ok()) << board.compiled.errors;
    board.line(2).high = true;
    ASSERT_EQ(board.open(), HalStatus::OK);
    HalStatus status = HalStatus::FAILED;
    EXPECT_EQ(board.read(status),
              (std::map<std::uint32_t, bool>{{0, false}, {2, true}}));
    EXPECT_EQ(status, HalStatus::OK);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
