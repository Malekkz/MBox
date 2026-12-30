// The hand-over of a channel's lines (driver interface contract 13.5; #107
// 107-d2b, D-404): what each line of a new configuration keeps of the old
// one, by the backend's bindings (F3), and the simulator's reconfiguration
// in place. Review by a person: fail-safe output behaviour.

#include "handover.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/io/io_hal.h"
#include "simulator.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::CompiledChannel;
using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using driver::LineChange;
using driver::LineChangeKind;
using test::compile_io;
using test::IoCompiled;
using test::TestClock;

constexpr std::uint32_t NO_OLD = LineChange::NO_POINT;

// The keys of the tree's lines, each changeable.
struct Keys {
    std::string channel = "backend: simulator";
    std::string button = "line: 1, direction: input";
    std::string level = "channel: level";  // an analog input: simulator only
    std::string lamp_name = "lamp";
    std::string lamp = "line: 2, direction: output, at_start: hold";
    bool button_first = true;  // else `level` before `button`
};

// Points: `button` (digital input) and `level` (by default an analog input), in
// the order `keys` says, then `lamp` (an output line, safe state on).
std::string tree(const Keys& keys) {
    const std::string button =
        "          - { name: button, address: { " + keys.button + " } }\n";
    const std::string level =
        "          - { name: level, address: { " + keys.level + " } }\n";
    return test::io_tree(
        keys.channel,
        (keys.button_first ? button + level : level + button) +
            "          - { name: " + keys.lamp_name +
            ", access: rw, storage: volatile, address: { " + keys.lamp +
            " } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1." +
            keys.lamp_name + ", no_feedback: true }\n");
}

IoCompiled compiled(const Keys& keys) {
    IoCompiled out = compile_io(tree(keys));
    EXPECT_TRUE(out.status.ok()) << out.errors;
    return out;
}

// What each of the three points of `next` keeps of `old`.
std::array<LineChange, 3> classify(const Keys& old, const Keys& next) {
    const IoCompiled before = compiled(old);
    const IoCompiled after = compiled(next);
    std::array<LineChange, 3> out{};
    if (before.config.channels.empty() || after.config.channels.empty()) {
        ADD_FAILURE() << "not compiled";
        return out;
    }
    const TestClock clock;
    const IoHal hal(clock);
    EXPECT_EQ(detail::points_of(after.config.channels.at(0)), out.size());
    hal.classify_change(before.config.channels.at(0),
                        after.config.channels.at(0), out);
    return out;
}

testing::AssertionResult is(const LineChange& change, LineChangeKind kind,
                            std::uint32_t old_point) {
    if (change.kind == kind && change.old_point == old_point) {
        return testing::AssertionSuccess();
    }
    return testing::AssertionFailure()
           << "kind " << static_cast<int>(change.kind) << " old point "
           << change.old_point;
}

// Nothing changed: every line is SAME, on its own point.
TEST(HandOverClassify, AnUnchangedChannelIsSameEverywhere) {
    const std::array<LineChange, 3> out = classify({}, {});
    EXPECT_TRUE(is(out[0], LineChangeKind::SAME, 0));
    EXPECT_TRUE(is(out[1], LineChangeKind::SAME, 1));
    EXPECT_TRUE(is(out[2], LineChangeKind::SAME, 2));
}

// What the electrical level means: `active_low` is always REPLACE, never
// RECONFIGURE (the SCADA ruling on D-404); the old point is still named, so
// its output ends.
TEST(HandOverClassify, ActiveLowIsAlwaysReplace) {
    Keys next;
    next.lamp = "line: 2, direction: output, at_start: hold, active_low: true";
    const std::array<LineChange, 3> out = classify({}, next);
    EXPECT_TRUE(is(out[2], LineChangeKind::REPLACE, 2));
    EXPECT_TRUE(is(out[0], LineChangeKind::SAME, 0));
}

// An analog input's `filter` or `clamp` changed: RECONFIGURE, its old
// point named, never SAME, so that its filter state is not carried as if
// nothing had changed (D-412's carry-over rule for 107-d2d).
TEST(HandOverClassify, AFilterOrClampChangeIsNotSame) {
    for (const char* level :
         {"channel: level, filter: 2s", "channel: level, clamp: [0, 100]"}) {
        SCOPED_TRACE(level);
        Keys next;
        next.level = level;
        const std::array<LineChange, 3> out = classify({}, next);
        EXPECT_TRUE(is(out[1], LineChangeKind::RECONFIGURE, 1));
        EXPECT_TRUE(is(out[0], LineChangeKind::SAME, 0));
        const Keys old = next;
        const std::array<LineChange, 3> unchanged = classify(old, next);
        EXPECT_TRUE(is(unchanged[1], LineChangeKind::SAME, 1));
    }
}

// An output's `bias` defines "off" where its line is open-drain or keeps
// its bias in output mode (SCADA's review of PR 655): REPLACE, its old
// point named, never RECONFIGURE.
TEST(HandOverClassify, AnOutputsBiasIsReplace) {
    Keys next;
    next.lamp = "line: 2, direction: output, at_start: hold, bias: pull_up";
    const std::array<LineChange, 3> out = classify({}, next);
    EXPECT_TRUE(is(out[2], LineChangeKind::REPLACE, 2));
    EXPECT_TRUE(is(out[0], LineChangeKind::SAME, 0));
}

// The C++ review of PR 655: a line whose direction changes is REPLACE both
// ways. The button and the lamp swap lines: line 2, the lamp's output,
// becomes the button's input, and line 1 the lamp's output.
TEST(HandOverClassify, ADirectionChangeIsReplaceBothWays) {
    Keys next;
    next.button = "line: 2, direction: input";
    next.lamp = "line: 1, direction: output, at_start: hold";
    const std::array<LineChange, 3> out = classify({}, next);
    EXPECT_TRUE(is(out[0], LineChangeKind::REPLACE, 2));  // output to input
    EXPECT_TRUE(is(out[2], LineChangeKind::REPLACE, 0));  // input to output
}

// Another line is a new line: REPLACE with no old point.
TEST(HandOverClassify, AnotherLineIsANewLine) {
    Keys next;
    next.lamp = "line: 5, direction: output, at_start: hold";
    EXPECT_TRUE(is(classify({}, next)[2], LineChangeKind::REPLACE, NO_OLD));
    // A line named where it was numbered is not known to be the same one.
    next.lamp = "line: two, direction: output, at_start: hold";
    EXPECT_TRUE(is(classify({}, next)[2], LineChangeKind::REPLACE, NO_OLD));
}

// Settings of the same line, its meaning unchanged: RECONFIGURE.
TEST(HandOverClassify, ASettingOfTheSameLineIsReconfigure) {
    Keys next;
    next.button = "line: 1, direction: input, debounce: 20ms";
    EXPECT_TRUE(is(classify({}, next)[0], LineChangeKind::RECONFIGURE, 0));
    next.button = "line: 1, direction: input, bias: pull_up";
    EXPECT_TRUE(is(classify({}, next)[0], LineChangeKind::RECONFIGURE, 0));
}

// A point renamed on the same line, or moved within the channel, is found
// by its line (C++ (a) of D-404), not by its name or its place.
TEST(HandOverClassify, APointIsFoundByItsLine) {
    Keys renamed;
    renamed.lamp_name = "light";
    EXPECT_TRUE(is(classify({}, renamed)[2], LineChangeKind::SAME, 2));
    Keys moved;
    moved.button_first = false;  // level 0, button 1
    const std::array<LineChange, 3> out = classify({}, moved);
    EXPECT_TRUE(is(out[0], LineChangeKind::SAME, 1));
    EXPECT_TRUE(is(out[1], LineChangeKind::SAME, 0));
}

// A feedback input's `bias` is what its level means (CS 7.2): REPLACE; the
// same change on an input that is no feedback is RECONFIGURE (above).
TEST(HandOverClassify, AFeedbackInputsBiasIsReplace) {
    IoCompiled before = compiled({});
    Keys next_keys;
    next_keys.button = "line: 1, direction: input, bias: pull_up";
    IoCompiled after = compiled(next_keys);
    ASSERT_FALSE(before.config.channels.empty());
    ASSERT_FALSE(after.config.channels.empty());
    for (IoCompiled* each : {&before, &after}) {
        driver::CompiledOutput& lamp =
            each->config.channels.at(0).devices.at(0).outputs.at(0);
        lamp.feedback_points[0] = 0;  // the button
        lamp.feedback_count = 1;
    }
    const TestClock clock;
    const IoHal hal(clock);
    std::array<LineChange, 3> out{};
    hal.classify_change(before.config.channels.at(0),
                        after.config.channels.at(0), out);
    EXPECT_TRUE(is(out[0], LineChangeKind::REPLACE, 0));
}

// Another chip is other lines: every point REPLACE with no old point.
TEST(HandOverClassify, AnotherChipHasNoneOfTheOldLines) {
    Keys old_keys;
    old_keys.channel = "backend: gpio, chip: board";
    old_keys.level = "line: 7, direction: input";  // no analog on gpio
    Keys next_keys = old_keys;
    next_keys.channel = "backend: gpio, chip: other";
    const std::array<LineChange, 3> out = classify(old_keys, next_keys);
    for (const LineChange& change : out) {
        EXPECT_TRUE(is(change, LineChangeKind::REPLACE, NO_OLD));
    }
    // The same chip: the same lines.
    EXPECT_TRUE(is(classify(old_keys, old_keys)[0], LineChangeKind::SAME, 0));
}

// `out` not sized to `next` (a caller's mistake): every entry REPLACE with
// no old point, so that no line is kept by it (DI 13.5's precondition).
TEST(HandOverClassify, AnOutOfAnotherSizeKeepsNoLine) {
    const IoCompiled before = compiled({});
    const IoCompiled after = compiled({});
    ASSERT_FALSE(before.config.channels.empty());
    ASSERT_FALSE(after.config.channels.empty());
    const TestClock clock;
    const IoHal hal(clock);
    std::array<LineChange, 4> out{};
    out.fill({.kind = LineChangeKind::SAME, .old_point = 0});
    hal.classify_change(before.config.channels.at(0),
                        after.config.channels.at(0), out);
    for (const LineChange& change : out) {
        EXPECT_TRUE(is(change, LineChangeKind::REPLACE, NO_OLD));
    }
}

// The simulator reconfigured in place.
struct HandedOver {
    TestClock clock;
    std::unique_ptr<IoHal> hal;
    std::unique_ptr<IoCompiled> old;
    std::unique_ptr<IoCompiled> next;
    std::unique_ptr<HalChannelState> state;
};

// `old` opened, the lamp written on, then `next`'s changes classified.
void open_and_write(HandedOver& out, const Keys& old_keys,
                    const Keys& next_keys) {
    out.hal = std::make_unique<IoHal>(out.clock);
    out.old = std::make_unique<IoCompiled>(compiled(old_keys));
    out.next = std::make_unique<IoCompiled>(compiled(next_keys));
    ASSERT_FALSE(out.old->config.channels.empty());
    ASSERT_FALSE(out.next->config.channels.empty());
    ASSERT_EQ(out.hal->open_channel(out.old->config.channels.at(0),
                                    driver::OpenKind::START, out.state),
              HalStatus::OK);
    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 2, .value = driver::raw_bool(true)}};
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(out.hal->write_outputs(out.old->config.channels.at(0), *out.state,
                                     writes, results),
              HalStatus::OK);
    // The level on the wire: low where the old lamp is `active_low` (#664).
    const bool active_low =
        old_keys.lamp.find("active_low: true") != std::string::npos;
    ASSERT_EQ(detail::simulator_level(*out.state, 2), !active_low);
}

std::array<LineChange, 3> changes_of(const HandedOver& handed) {
    std::array<LineChange, 3> out{};
    handed.hal->classify_change(handed.old->config.channels.at(0),
                                handed.next->config.channels.at(0), out);
    return out;
}

// Both halves of the hand-over, as the framework makes them (DI 13.5).
HalStatus hand_over(const HandedOver& handed,
                    std::span<const LineChange> changes) {
    const CompiledChannel& old = handed.old->config.channels.at(0);
    const CompiledChannel& next = handed.next->config.channels.at(0);
    const HalStatus released =
        handed.hal->release_lines(old, next, changes, *handed.state);
    return released != HalStatus::OK ? released
                                     : handed.hal->reconfigure_channel(
                                           old, next, changes, *handed.state);
}

// A kept output keeps the level it was written, through a change elsewhere
// and through a move within the channel; nothing is placed again.
TEST(HandOverReconfigure, AKeptOutputKeepsItsLevel) {
    HandedOver handed;
    Keys next;
    next.button = "line: 1, direction: input, debounce: 20ms";
    next.button_first = false;
    open_and_write(handed, {}, next);
    ASSERT_FALSE(HasFatalFailure());
    const std::array<LineChange, 3> changes = changes_of(handed);
    ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), true);
}

// A kept `active_low` output keeps its level on the wire, and it is still
// inverted after the hand-over: its next write of off drives the line high
// (#664; `active_low` on both sides, or the line would be REPLACE).
TEST(HandOverReconfigure, AKeptActiveLowOutputStaysInverted) {
    HandedOver handed;
    Keys keys;
    keys.lamp = "line: 2, direction: output, active_low: true, at_start: hold";
    Keys next = keys;
    next.button = "line: 1, direction: input, debounce: 20ms";
    open_and_write(handed, keys, next);
    ASSERT_FALSE(HasFatalFailure());
    const std::array<LineChange, 3> changes = changes_of(handed);
    ASSERT_NE(changes[2].kind, LineChangeKind::REPLACE);
    ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), false);
    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 2, .value = driver::raw_bool(false)}};
    std::array<HalWriteResult, 1> results{};
    ASSERT_EQ(handed.hal->write_outputs(handed.next->config.channels.at(0),
                                        *handed.state, writes, results),
              HalStatus::OK);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), true);
}

// A REPLACE output is a new output, requested by its `at_start`: `safe`
// places its safe state (on), `hold` the fresh line's 0. The REPLACE comes
// from a change of `active_low`. The new line's level is on the wire, so
// `safe` on an `active_low` line is low (#664).
struct ReplacedCase {
    std::string old_lamp;
    std::string next_lamp;
    bool wire;  // the new line's level on the wire
};

TEST(HandOverReconfigure, AReplacedOutputIsPlacedByItsAtStart) {
    const std::string inverted =
        "line: 2, direction: output, active_low: true, at_start: ";
    const std::string plain = "line: 2, direction: output, at_start: ";
    for (const ReplacedCase& each :
         {ReplacedCase{inverted + "hold", plain + "safe", true},
          ReplacedCase{inverted + "hold", plain + "hold", false},
          ReplacedCase{plain + "hold", inverted + "safe", false}}) {
        HandedOver handed;
        Keys old_keys;
        old_keys.lamp = each.old_lamp;
        Keys next;
        next.lamp = each.next_lamp;
        open_and_write(handed, old_keys, next);
        ASSERT_FALSE(HasFatalFailure());
        const std::array<LineChange, 3> changes = changes_of(handed);
        ASSERT_EQ(changes[2].kind, LineChangeKind::REPLACE);
        ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
        EXPECT_EQ(detail::simulator_level(*handed.state, 2), each.wire)
            << each.next_lamp;
    }
}

// The lamp's level found at the open and then at the hand-over, for a lamp
// held at both; `replaced` changes its polarity, which makes it a new output.
void found_at_open_and_hand_over(bool replaced,
                                 std::array<driver::LineLevel, 2>& out) {
    HandedOver handed;
    Keys old_keys;
    old_keys.lamp = "line: 2, direction: output, at_start: hold";
    Keys next = old_keys;
    if (replaced) {
        next.lamp += ", active_low: true";
    }
    open_and_write(handed, old_keys, next);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    std::array<driver::LineLevel, 3> found{};
    handed.hal->found_levels(handed.old->config.channels.at(0), *handed.state,
                             found);
    out[0] = found[2];
    const std::array<LineChange, 3> changes = changes_of(handed);
    ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
    handed.hal->found_levels(handed.next->config.channels.at(0), *handed.state,
                             found);
    out[1] = found[2];
}

// The levels found are the last call's (DI 13.5; D-411): after the open the
// held lamp's; after a hand-over none for a lamp kept, and the fresh line's
// for one that is new and held.
TEST(HandOverReconfigure, TheLevelsFoundAreTheLastCalls) {
    using driver::LineLevel;
    std::array<LineLevel, 2> kept{};
    found_at_open_and_hand_over(false, kept);
    EXPECT_EQ(kept[0], LineLevel::LOW);
    EXPECT_EQ(kept[1], LineLevel::NOT_KNOWN);
    std::array<LineLevel, 2> replaced{};
    found_at_open_and_hand_over(true, replaced);
    EXPECT_EQ(replaced[0], LineLevel::LOW);
    // The fresh line is low on the wire, which is on for `active_low`.
    EXPECT_EQ(replaced[1], LineLevel::HIGH);
}

// FAILED leaves the state as it was, still good for its close: changes not
// sized to `next`, and a channel of a backend that does not reconfigure.
TEST(HandOverReconfigure, AFailedReconfigurationChangesNothing) {
    HandedOver handed;
    Keys next;
    next.lamp = "line: 2, direction: output, active_low: true, at_start: safe";
    open_and_write(handed, {}, next);
    ASSERT_FALSE(HasFatalFailure());
    std::array<LineChange, 3> changes = changes_of(handed);
    EXPECT_EQ(hand_over(handed, std::span<const LineChange>(changes).first(2)),
              HalStatus::FAILED);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), true);
    handed.hal->close_channel(handed.old->config.channels.at(0), *handed.state);
}

// The second half only after the first, and once (the C++ review of the
// 107-g3c plan; D-404).
TEST(HandOverReconfigure, TheSecondHalfNeedsTheFirstAndRunsOnce) {
    HandedOver handed;
    open_and_write(handed, {}, {});
    ASSERT_FALSE(HasFatalFailure());
    const std::array<LineChange, 3> changes = changes_of(handed);
    const CompiledChannel& old = handed.old->config.channels.at(0);
    const CompiledChannel& next = handed.next->config.channels.at(0);
    EXPECT_EQ(
        handed.hal->reconfigure_channel(old, next, changes, *handed.state),
        HalStatus::FAILED);
    EXPECT_EQ(hand_over(handed, changes), HalStatus::OK);
    EXPECT_EQ(
        handed.hal->reconfigure_channel(old, next, changes, *handed.state),
        HalStatus::FAILED);
    handed.hal->close_channel(next, *handed.state);
}

// What the first half makes ready is the state's own: `old`, `next` and the
// changes it was given may all go, equal ones serving the second half (under
// the address sanitizer).
TEST(HandOverReconfigure, TheFirstHalfKeepsNoPointer) {
    HandedOver handed;
    Keys next;
    next.button_first = false;
    open_and_write(handed, {}, next);
    ASSERT_FALSE(HasFatalFailure());
    {
        const std::array<LineChange, 3> changes = changes_of(handed);
        ASSERT_EQ(handed.hal->release_lines(handed.old->config.channels.at(0),
                                            handed.next->config.channels.at(0),
                                            changes, *handed.state),
                  HalStatus::OK);
    }
    handed.old = std::make_unique<IoCompiled>(compiled({}));
    handed.next = std::make_unique<IoCompiled>(compiled(next));
    const std::array<LineChange, 3> again = changes_of(handed);
    EXPECT_EQ(handed.hal->reconfigure_channel(
                  handed.old->config.channels.at(0),
                  handed.next->config.channels.at(0), again, *handed.state),
              HalStatus::OK);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), true);
}

// After an OK reconfiguration the state refers to `next` only (C++ (d) 1 of
// D-404): `old` is destroyed, and the reads and writes go on with `next`.
// Under the address sanitizer a use of `old` would be reported.
TEST(HandOverReconfigure, TheOldConfigurationMayGoOnceReconfigured) {
    HandedOver handed;
    Keys next;
    next.button_first = false;
    open_and_write(handed, {}, next);
    ASSERT_FALSE(HasFatalFailure());
    const std::array<LineChange, 3> changes = changes_of(handed);
    ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
    handed.old.reset();
    const CompiledChannel& channel = handed.next->config.channels.at(0);
    std::array<driver::DeliveredSample, 4> storage{};
    driver::SampleSink sink(storage);
    EXPECT_EQ(handed.hal->read_inputs(channel, *handed.state, sink),
              HalStatus::OK);
    const std::array<HalWrite, 1> writes{
        HalWrite{.point = 2, .value = driver::raw_bool(false)}};
    std::array<HalWriteResult, 1> results{};
    EXPECT_EQ(
        handed.hal->write_outputs(channel, *handed.state, writes, results),
        HalStatus::OK);
    EXPECT_EQ(results[0], HalWriteResult::OK);
    EXPECT_EQ(detail::simulator_level(*handed.state, 2), false);
    handed.hal->close_channel(channel, *handed.state);
}

// A digital input's sample of one read of `channel`: 0 or 1, or -1 when
// point `point` was not read.
int sample_of(const IoHal& hal, const CompiledChannel& channel,
              HalChannelState& state, std::uint32_t point) {
    std::array<driver::DeliveredSample, 4> storage{};
    driver::SampleSink sink(storage);
    EXPECT_EQ(hal.read_inputs(channel, state, sink), HalStatus::OK);
    for (const driver::DeliveredSample& sample : sink.samples()) {
        if (sample.point == point) {
            return static_cast<int>(sample.sample.raw.number_u);
        }
    }
    return -1;
}

// Hazard 2 of D-404 (the C++ review of PR 647): a debounced input whose
// point moves index between the two configurations keeps its debounce
// state, a change of level pending included, through the correspondence;
// the reads of `next` index by `next`'s size alone (under the address
// sanitizer). The input reads 1 from the open, goes to 0 at 0.6 s (the
// square's second half), and its 200 ms debounce holds 1 until 0.8 s. A
// debounce started afresh at the move would take 0 at once.
// A channel whose debounced `button` (200 ms, a square of 1 s) is at point
// 0, opened; `next` has it at point 1.
// With `debounce` in `next` in place of 200 ms, and the button left at
// point 0 unless `moved`.
void open_debounced(HandedOver& handed, std::string_view debounce = "200ms",
                    bool moved = true) {
    Keys old_keys;
    old_keys.button =
        "line: 1, direction: input, debounce: 200ms, profile: { type: square, "
        "period: 1s }";
    Keys next_keys = old_keys;
    next_keys.button =
        "line: 1, direction: input, debounce: " + std::string(debounce) +
        ", profile: { type: square, period: 1s }";
    next_keys.button_first = !moved;
    handed.hal = std::make_unique<IoHal>(handed.clock);
    handed.old = std::make_unique<IoCompiled>(compiled(old_keys));
    handed.next = std::make_unique<IoCompiled>(compiled(next_keys));
    ASSERT_FALSE(handed.old->config.channels.empty());
    ASSERT_FALSE(handed.next->config.channels.empty());
    ASSERT_EQ(handed.hal->open_channel(handed.old->config.channels.at(0),
                                       driver::OpenKind::START, handed.state),
              HalStatus::OK);
}

// `old` reconfigured to `next`, the button found `kind` at its point
// `point` of `next`, then `old` destroyed.
void move_button(HandedOver& handed, LineChangeKind kind = LineChangeKind::SAME,
                 std::size_t point = 1) {
    const std::array<LineChange, 3> changes = changes_of(handed);
    ASSERT_TRUE(is(changes.at(point), kind, 0));
    ASSERT_EQ(hand_over(handed, changes), HalStatus::OK);
    handed.old.reset();
}

TEST(HandOverReconfigure, AMovedInputKeepsItsDebounce) {
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    HandedOver handed;
    const std::int64_t opened = handed.clock.now_ns;
    open_debounced(handed);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(sample_of(*handed.hal, handed.old->config.channels.at(0),
                        *handed.state, 0),
              1);
    handed.clock.now_ns = opened + 600 * NS_PER_MS;  // 0 from here: pending
    EXPECT_EQ(sample_of(*handed.hal, handed.old->config.channels.at(0),
                        *handed.state, 0),
              1);
    move_button(handed);
    ASSERT_FALSE(HasFatalFailure());
    const CompiledChannel& channel = handed.next->config.channels.at(0);
    handed.clock.now_ns = opened + 700 * NS_PER_MS;
    EXPECT_EQ(sample_of(*handed.hal, channel, *handed.state, 1), 1);
    handed.clock.now_ns = opened + 850 * NS_PER_MS;  // 250 ms since
    EXPECT_EQ(sample_of(*handed.hal, channel, *handed.state, 1), 0);
    handed.hal->close_channel(channel, *handed.state);
}

// The C++ review of PR 655: a RECONFIGURE of the debounce's duration keeps
// the change in progress. Pending since 0.6 s, the input holds 1 under the
// new 300 ms until 0.9 s; a debounce started afresh would take 0 at once.
TEST(HandOverReconfigure, ANewDebounceDurationKeepsAChangePending) {
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    HandedOver handed;
    const std::int64_t opened = handed.clock.now_ns;
    open_debounced(handed, "300ms", false);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(sample_of(*handed.hal, handed.old->config.channels.at(0),
                        *handed.state, 0),
              1);
    handed.clock.now_ns = opened + 600 * NS_PER_MS;  // 0 from here: pending
    EXPECT_EQ(sample_of(*handed.hal, handed.old->config.channels.at(0),
                        *handed.state, 0),
              1);
    move_button(handed, LineChangeKind::RECONFIGURE, 0);
    ASSERT_FALSE(HasFatalFailure());
    const CompiledChannel& channel = handed.next->config.channels.at(0);
    handed.clock.now_ns = opened + 850 * NS_PER_MS;  // 250 ms: under 300
    EXPECT_EQ(sample_of(*handed.hal, channel, *handed.state, 0), 1);
    handed.clock.now_ns = opened + 950 * NS_PER_MS;  // 350 ms since
    EXPECT_EQ(sample_of(*handed.hal, channel, *handed.state, 0), 0);
    handed.hal->close_channel(channel, *handed.state);
}

// Two channels of one backend that reconfigures: the simulator, and `gpio`
// where it is built (107-g3). A channel whose backend changed under its name
// is reopened quietly, never a counted fallback (the C++ review of PR 663),
// and so is `iio`, which does not reconfigure yet.
TEST(HandOverReconfigure, OnlyOneBackendsChannelsAreReconfigured) {
    const IoCompiled simulator = compiled({});
    Keys gpio_keys;
    gpio_keys.channel = "backend: gpio, chip: board";
    gpio_keys.level = "line: 7, direction: input";
    const IoCompiled gpio = compiled(gpio_keys);
    ASSERT_FALSE(simulator.config.channels.empty());
    ASSERT_FALSE(gpio.config.channels.empty());
    const CompiledChannel& first = simulator.config.channels.at(0);
    const CompiledChannel& second = gpio.config.channels.at(0);
    const TestClock clock;
    const IoHal hal(clock);
    EXPECT_TRUE(hal.reconfigures(first, first));
    EXPECT_FALSE(hal.reconfigures(first, second));
    EXPECT_FALSE(hal.reconfigures(second, first));
    EXPECT_EQ(hal.reconfigures(second, second), SCADA_IO_GPIO_V2 != 0);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
