// The `gpio` backend's hand-over (driver interface contract 13.5; #107 slice
// 107-g3c-2, D-404, D-411), on a kernel the test makes up
// (`gpio_fake_kernel.h`), which answers EBUSY for a line another request
// holds: what each half does to each line, that a failure of the first
// releases nothing, and that every line is released once in the end. Levels
// here are the line's own, before `active_low`.

#include "gpio_fake_kernel.h"
#include "gpio_fixture.h"
#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/io/gpio_kernel.h"
#include "scada/io/io_hal.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
using driver::LineLevel;
using driver::OpenKind;
using test::FakeEvent;
using test::FakeLine;
using test::Fixture;
using test::input;
using test::IoCompiled;
using Kind = test::FakeEvent::Kind;
using Offsets = std::set<std::uint32_t>;

// A point and its output, of a tree.
struct Text {
    std::string points;
    std::string outputs;

    friend Text operator+(Text left, const Text& right) {
        left.points += right.points;
        left.outputs += right.outputs;
        return left;
    }
};

Text in(std::string_view name, std::string_view line,
        std::string_view more = {}) {
    return {.points = input(name, line, more), .outputs = {}};
}

// The output `line`, its safe state on.
Text lamp(std::string_view name, std::string_view line,
          std::string_view at_start, std::string_view more = {}) {
    Text out;
    out.points.append("          - { name: ")
        .append(name)
        .append(", access: rw, storage: volatile, address: { line: ")
        .append(line)
        .append(", direction: output, at_start: ")
        .append(at_start)
        .append(more)
        .append(" } }\n");
    out.outputs.append("  - { name: ")
        .append(name)
        .append("_cmd, area: a, safe_state: on, kind: single, target: d1.")
        .append(name)
        .append(", no_feedback: true }\n");
    return out;
}

// A configuration of one `gpio` channel on the chip `chip`, with `scan` if
// one is given.
struct Version {
    explicit Version(const Text& text, std::string_view chip = "board",
                     std::string_view scan = {}) {
        std::string channel = "backend: gpio, chip: ";
        channel += chip;
        if (!scan.empty()) {
            channel.append(", scan: ").append(scan);
        }
        compiled =
            test::compile_io(test::io_tree(channel, text.points, text.outputs));
    }
    [[nodiscard]] const CompiledChannel& channel() const {
        return compiled.config.channels.at(0);
    }

    IoCompiled
        compiled;  // NOLINT(misc-non-private-member-variables-in-classes): a test's fixture
};

// A board of 128 lines, and an I/O HAL on it.
struct Board : Fixture {
    Board() : Fixture(in("unused", "0").points) {
        kernel.add_chip("gpiochip0", "board", 128);
    }
    [[nodiscard]] FakeLine& line(std::uint32_t offset) const {
        return kernel.chip_model.at(0).lines.at(offset);
    }
    [[nodiscard]] Offsets held() const { return kernel.held_offsets(0); }
    [[nodiscard]] std::unique_ptr<HalChannelState> opened(
        const Version& version) const {
        std::unique_ptr<HalChannelState> out;
        EXPECT_TRUE(version.compiled.status.ok()) << version.compiled.errors;
        EXPECT_EQ(hal->open_channel(version.channel(), OpenKind::START, out),
                  HalStatus::OK);
        kernel.events.clear();
        return out;
    }
    [[nodiscard]] std::vector<LineChange> changes(const Version& old,
                                                  const Version& next) const {
        std::size_t points = 0;
        for (const driver::CompiledDevice& device : next.channel().devices) {
            points += device.points.size();
        }
        std::vector<LineChange> out(points);
        hal->classify_change(old.channel(), next.channel(), out);
        return out;
    }
    [[nodiscard]] HalStatus release(const Version& old, const Version& next,
                                    HalChannelState& lines) const {
        return hal->release_lines(old.channel(), next.channel(),
                                  changes(old, next), lines);
    }
    [[nodiscard]] HalStatus request(const Version& old, const Version& next,
                                    HalChannelState& lines) const {
        return hal->reconfigure_channel(old.channel(), next.channel(),
                                        changes(old, next), lines);
    }
    [[nodiscard]] HalWriteResult write(const Version& version,
                                       HalChannelState& lines,
                                       std::uint32_t point, bool high) const {
        const std::array<HalWrite, 1> writes{
            HalWrite{.point = point, .value = driver::raw_bool(high)}};
        std::array<HalWriteResult, 1> results{HalWriteResult::NOT_WRITTEN};
        (void)hal->write_outputs(version.channel(), lines, writes, results);
        return results[0];
    }
    // The samples of one read, by point.
    [[nodiscard]] std::map<std::uint32_t, bool> samples(
        const Version& version, HalChannelState& lines) const {
        std::array<driver::DeliveredSample, 128> storage{};
        driver::SampleSink sink(storage);
        EXPECT_EQ(hal->read_inputs(version.channel(), lines, sink),
                  HalStatus::OK);
        std::map<std::uint32_t, bool> out;
        for (const driver::DeliveredSample& each : sink.samples()) {
            out[each.point] = each.sample.raw.number_u != 0;
        }
        return out;
    }
    // The events of `kind`, as the lines' offsets in order.
    [[nodiscard]] std::vector<std::uint32_t> lines_of(Kind kind) const {
        std::vector<std::uint32_t> out;
        for (const FakeEvent& each : kernel.events) {
            if (each.kind == kind) {
                out.push_back(each.offset);
            }
        }
        return out;
    }
    // Closes `of`: no request and no chip is left open.
    void close(const Version& version, HalChannelState& lines) const {
        hal->close_channel(version.channel(), lines);
        EXPECT_TRUE(kernel.live.empty());
        EXPECT_EQ(kernel.open_chips, 0);
    }
};

using Several = std::vector<std::uint32_t>;

// --- The two halves --------------------------------------------------------

// A line that moves between two channels: the first half of both frees it,
// so the second half of its new channel is not refused.
TEST(GpioHandOver, ALineThatMovesBetweenChannelsIsFreeWhenItIsRequested) {
    const Board board;
    const Version one_old(lamp("a", "1", "hold") + lamp("b", "2", "hold"));
    const Version two_old(lamp("c", "3", "hold"));
    const Version one_next(lamp("a", "1", "hold"));
    const Version two_next(lamp("c", "3", "hold") + lamp("b", "2", "safe"));
    const auto one = board.opened(one_old);
    const auto two = board.opened(two_old);
    // The other order: the new channel's first half comes first.
    ASSERT_EQ(board.release(two_old, two_next, *two), HalStatus::OK);
    ASSERT_EQ(board.release(one_old, one_next, *one), HalStatus::OK);
    EXPECT_EQ(board.held(), (Offsets{1, 3}));
    ASSERT_EQ(board.request(two_old, two_next, *two), HalStatus::OK);
    ASSERT_EQ(board.request(one_old, one_next, *one), HalStatus::OK);
    EXPECT_EQ(board.held(), (Offsets{1, 2, 3}));
    EXPECT_TRUE(board.line(2).driven);  // its `at_start: safe`
    EXPECT_EQ(board.lines_of(Kind::RELEASED), Several{2});
    EXPECT_EQ(board.lines_of(Kind::REQUESTED), Several{2});
    board.hal->close_channel(one_next.channel(), *one);
    board.close(two_next, *two);
}

// A SAME output, renamed and moved within the channel, is not touched: no
// event on its line, and the next write goes to it.
TEST(GpioHandOver, AKeptOutputIsNotTouched) {
    const Board board;
    const Version old(in("x", "5") + lamp("a", "1", "safe") +
                      lamp("b", "2", "safe"));
    const Version next(lamp("renamed", "2", "safe") + in("x", "5"));
    const auto state = board.opened(old);
    ASSERT_EQ(board.write(old, *state, 2, false), HalWriteResult::OK);
    board.kernel.events.clear();
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.lines_of(Kind::RELEASED), Several{1});
    EXPECT_TRUE(board.lines_of(Kind::REQUESTED).empty());
    EXPECT_TRUE(board.lines_of(Kind::CONFIGURED).empty());
    EXPECT_FALSE(board.line(2).driven);
    EXPECT_EQ(board.write(next, *state, 0, true), HalWriteResult::OK);
    EXPECT_EQ(board.lines_of(Kind::SET), Several{2});
    board.close(next, *state);
}

// A REPLACE output is released in the first half and requested in the second
// as at a START, `safe` at its safe state and `hold` at the level found,
// which `found_levels` gives; a kept one has none.
TEST(GpioHandOver, AReplacedOutputIsRequestedByItsAtStart) {
    const Board board;
    const Version old(lamp("a", "1", "hold") + lamp("b", "2", "hold") +
                      lamp("c", "3", "hold"));
    const Version next(lamp("a", "1", "hold") +
                       lamp("b", "2", "safe", ", active_low: true") +
                       lamp("c", "3", "hold", ", active_low: true"));
    board.line(3).pull = true;
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.held(), Offsets{1});
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_FALSE(board.line(2).driven);  // on, `active_low`
    EXPECT_TRUE(board.line(3).driven);   // where the release left it
    std::array<LineLevel, 3> found{};
    board.hal->found_levels(next.channel(), *state, found);
    EXPECT_EQ(found, (std::array{LineLevel::NOT_KNOWN, LineLevel::NOT_KNOWN,
                                 LineLevel::LOW}));
    board.close(next, *state);
}

// The outputs are requested before the inputs (D-404, the C++ reviewer).
TEST(GpioHandOver, TheInputsAreRequestedLast) {
    const Board board;
    const Version old(in("x", "5"));
    const Version next(in("x", "5") + in("y", "6") + lamp("a", "1", "safe") +
                       lamp("b", "2", "hold"));
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.lines_of(Kind::REQUESTED), (Several{2, 1, 5, 6}));
    board.close(next, *state);
}

// --- An output reconfigured in place ---------------------------------------

// One output and the change RECONFIGURE of it, as a key of its own that is
// no part of its identity would give: `gpio` has none today (D-411).
struct InPlace {
    Version old{lamp("a", "1", "safe")};
    Version next{lamp("a", "1", "safe")};
    std::array<LineChange, 1> changes{
        LineChange{.kind = LineChangeKind::RECONFIGURE, .old_point = 0}};
};
HalStatus release(const Board& board, const InPlace& each,
                  HalChannelState& state) {
    return board.hal->release_lines(each.old.channel(), each.next.channel(),
                                    each.changes, state);
}
HalStatus request(const Board& board, const InPlace& each,
                  HalChannelState& state) {
    return board.hal->reconfigure_channel(
        each.old.channel(), each.next.channel(), each.changes, state);
}

// Configured in its own request at the level written last, never released.
class GpioInPlace : public testing::TestWithParam<bool> {};
TEST_P(GpioInPlace, AnOutputIsReconfiguredAtItsLevel) {
    const Board board;
    const InPlace each;
    const auto state = board.opened(each.old);
    ASSERT_EQ(board.write(each.old, *state, 0, GetParam()), HalWriteResult::OK);
    board.kernel.events.clear();
    ASSERT_EQ(release(board, each, *state), HalStatus::OK);
    EXPECT_TRUE(board.kernel.events.empty());
    ASSERT_EQ(request(board, each, *state), HalStatus::OK);
    EXPECT_EQ(
        board.kernel.events,
        (std::vector{FakeEvent{
            .kind = Kind::CONFIGURED, .offset = 1, .driven = GetParam()}}));
    board.close(each.next, *state);
}
INSTANTIATE_TEST_SUITE_P(Levels, GpioInPlace, testing::Bool());

// The level is not known after a write of unknown result: refused before
// anything is released; an OK write makes it known again.
TEST(GpioHandOver, AnOutputWhoseLevelIsNotKnownIsNotReconfigured) {
    const Board board;
    const InPlace each;
    const auto state = board.opened(each.old);
    board.line(1).set_error = EIO;
    ASSERT_EQ(board.write(each.old, *state, 0, true), HalWriteResult::UNKNOWN);
    board.kernel.events.clear();
    EXPECT_EQ(release(board, each, *state), HalStatus::FAILED);
    EXPECT_TRUE(board.kernel.events.empty());
    EXPECT_EQ(board.held(), Offsets{1});
    board.line(1).set_error = 0;
    ASSERT_EQ(board.write(each.old, *state, 0, true), HalWriteResult::OK);
    EXPECT_EQ(release(board, each, *state), HalStatus::OK);
    board.close(each.old, *state);
}

// A write refused did not reach the line: the level before it stands.
TEST(GpioHandOver, ARefusedWriteLeavesTheLevelKnown) {
    const Board board;
    const InPlace each;
    const auto state = board.opened(each.old);  // on, its safe state
    board.line(1).set_error = EPERM;
    ASSERT_EQ(board.write(each.old, *state, 0, false), HalWriteResult::REFUSED);
    ASSERT_EQ(release(board, each, *state), HalStatus::OK);
    ASSERT_EQ(request(board, each, *state), HalStatus::OK);
    EXPECT_TRUE(board.line(1).driven);
    board.close(each.next, *state);
}

// --- The inputs' requests --------------------------------------------------

// Every input SAME: neither released nor requested, so the kernel's debounce
// goes on; the samples have the points' new indexes.
TEST(GpioHandOver, AnInputRequestWithNoChangeIsKept) {
    const Board board;
    const Version old(lamp("a", "1", "hold") +
                      in("x", "5", ", debounce: 20ms") + in("y", "6"));
    const Version next(in("y2", "6") + in("x2", "5", ", debounce: 20ms"));
    const auto state = board.opened(old);
    const std::size_t made = board.kernel.requests_made.size();
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.kernel.requests_made.size(), made);
    EXPECT_EQ(board.lines_of(Kind::RELEASED), Several{1});
    board.line(5).high = true;
    EXPECT_EQ(board.samples(next, *state),
              (std::map<std::uint32_t, bool>{{0, false}, {1, true}}));
    board.close(next, *state);
}

// A changed, a new and a gone input of a shared request: the request is
// released once, whole, in the first half and made once in the second; no
// output is touched.
class GpioSharedInputs : public testing::TestWithParam<Text> {};
TEST_P(GpioSharedInputs, TheRequestIsMadeAgainWhole) {
    const Board board;
    const Version old(lamp("a", "1", "hold") + in("x", "5") + in("y", "6"));
    const Version next(lamp("a", "1", "hold") + GetParam());
    ASSERT_TRUE(next.compiled.status.ok()) << next.compiled.errors;
    const auto state = board.opened(old);
    const std::size_t made = board.kernel.requests_made.size();
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.held(), Offsets{1});
    EXPECT_EQ(board.lines_of(Kind::RELEASED), (Several{5, 6}));
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.kernel.requests_made.size(), made + 1);
    board.close(next, *state);
}
INSTANTIATE_TEST_SUITE_P(
    Changes, GpioSharedInputs,
    testing::Values(in("x", "5", ", debounce: 20ms") + in("y", "6"),
                    in("x", "5") + in("y", "6", ", active_low: true"),
                    in("x", "5") + in("y", "6") + in("z", "7"), in("x", "5")));

// The inputs of a whole request, 64 lines from line 0 on, the first with the
// keys `more`.
Text whole_request(std::string_view more = {}) {
    Text out = in("i0", "0", more);
    for (std::uint32_t each = 1; each < 64; ++each) {
        out = std::move(out) +
              in("i" + std::to_string(each), std::to_string(each));
    }
    return out;
}

// Two requests, of 64 lines and of one: a change in the second leaves the
// first as it is.
TEST(GpioHandOver, OnlyTheRequestWithAChangeIsMadeAgain) {
    const Board board;
    const Text first = whole_request();
    const Version old(first + in("last", "70"));
    const Version next(first + in("last", "70", ", debounce: 5ms"));
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.lines_of(Kind::RELEASED), Several{70});
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.lines_of(Kind::REQUESTED), Several{70});
    board.line(70).high = true;
    const std::map<std::uint32_t, bool> read = board.samples(next, *state);
    EXPECT_EQ(read.size(), 65U);
    EXPECT_TRUE(read.at(64));
    board.close(next, *state);
}

// A line the kernel cannot debounce, debounced in the decode: a change that
// is pending goes on through the hand-over, and is taken once the duration
// of the new channel has passed since its first sample, whether the request
// was kept (20 ms) or made again (50 ms).
struct Pending {
    Text next;
    bool made_again = false;
    std::int64_t due_ms = 0;  // of the change, 10 ms after the first read
};
class GpioDecodeHandOver : public testing::TestWithParam<Pending> {};
// The level of the first input `after_ms` past `start_ns`.
bool level_at(Board& board, const Version& version, HalChannelState& state,
              std::int64_t start_ns, std::int64_t after_ms) {
    board.clock.now_ns = start_ns + (after_ms * 1'000'000);
    return board.samples(version, state).at(0);
}
TEST_P(GpioDecodeHandOver, APendingChangeGoesOn) {
    Board board;
    board.line(5).can_debounce = false;
    const Version old(in("x", "5", ", debounce: 20ms"));
    const Version next(GetParam().next);
    const auto state = board.opened(old);
    const std::int64_t start = board.clock.now_ns;
    EXPECT_FALSE(level_at(board, old, *state, start, 0));
    board.line(5).high = true;
    EXPECT_FALSE(level_at(board, old, *state, start, 10));
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_NE(board.lines_of(Kind::RELEASED).empty(), GetParam().made_again);
    const std::int64_t due = GetParam().due_ms;
    EXPECT_FALSE(level_at(board, next, *state, start, due - 1));
    EXPECT_TRUE(level_at(board, next, *state, start, due));
    board.close(next, *state);
}
INSTANTIATE_TEST_SUITE_P(
    KeptOrMadeAgain, GpioDecodeHandOver,
    testing::Values(Pending{.next = in("x", "5", ", debounce: 20ms") +
                                    lamp("a", "1", "hold"),
                            .made_again = false,
                            .due_ms = 30},
                    Pending{.next = in("x", "5", ", debounce: 50ms"),
                            .made_again = true,
                            .due_ms = 60}));

// A debounce that the kernel takes at the hand-over leaves none in the
// decode, where another request's line stays debounced: its samples pass as
// they are.
TEST(GpioHandOver, ADebounceTheKernelTakesLeavesTheDecode) {
    const Board board;
    board.line(0).can_debounce = false;
    board.line(70).can_debounce = false;
    const Text first = whole_request(", debounce: 20ms");
    const Version old(first + in("last", "70", ", debounce: 20ms"));
    const Version next(first + in("last", "70", ", debounce: 50ms"));
    const auto state = board.opened(old);
    EXPECT_FALSE(board.samples(old, *state).at(64));
    board.line(70).can_debounce = true;
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    board.line(0).high = true;
    board.line(70).high = true;
    const std::map<std::uint32_t, bool> read = board.samples(next, *state);
    EXPECT_FALSE(read.at(0));
    EXPECT_TRUE(read.at(64));
    board.close(next, *state);
}

// --- Failures --------------------------------------------------------------

// What the first half finds wrong, it finds before the first release, and
// there is no second half; each logged with its reason.
struct Wrong {
    std::string reason;
    Text next;
    std::string chip = "board";
};
class GpioReleaseRefused : public testing::TestWithParam<Wrong> {};
TEST_P(GpioReleaseRefused, NothingIsReleased) {
    Board board;
    const Version old(lamp("a", "1", "hold") + in("x", "5"));
    const Version next(GetParam().next, GetParam().chip);
    const auto state = board.opened(old);
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    EXPECT_EQ(board.request(old, next, *state), HalStatus::FAILED);
    EXPECT_TRUE(board.kernel.events.empty());
    EXPECT_EQ(board.held(), (Offsets{1, 5}));
    board.close(old, *state);
    (void)board.records_now();
    EXPECT_EQ(
        board.records.count("MESSAGE_ID=io-gpio-channel-not-handed-over|"), 2U);
    EXPECT_EQ(board.records.count(GetParam().reason), 1U);
}
INSTANTIATE_TEST_SUITE_P(
    Reasons, GpioReleaseRefused,
    testing::Values(Wrong{.reason = "no GPIO chip is labelled other",
                          .next = lamp("a", "1", "hold"),
                          .chip = "other"},
                    Wrong{.reason = "line 200 is not on the chip",
                          .next = lamp("a", "1", "hold") + in("x", "5") +
                                  in("far", "200")},
                    Wrong{.reason = "two points are line 5",
                          .next = lamp("a", "1", "hold") + in("x", "5") +
                                  in("same", "line5")}));

// Each failing call of the first half: nothing released.
TEST(GpioHandOver, AKernelErrorBeforeTheReleaseReleasesNothing) {
    Board board;
    const Version old(lamp("a", "1", "hold") + in("x", "5"));
    const Version next(lamp("b", "2", "hold") + in("x", "5"));
    const auto state = board.opened(old);
    board.kernel.list_error = EIO;
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    board.kernel.list_error = 0;
    board.kernel.chip_model.at(0).open_error = EACCES;
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    board.kernel.chip_model.at(0).open_error = 0;
    board.kernel.chip_model.at(0).info_error = EIO;
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    board.kernel.chip_model.at(0).info_error = 0;
    board.kernel.line_info_error = EIO;
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    board.kernel.line_info_error = 0;
    EXPECT_TRUE(board.kernel.events.empty());
    EXPECT_EQ(board.held(), (Offsets{1, 5}));
    board.close(old, *state);
}

// `changes` that name an old point that is not there, one twice, or an
// output for an input's line, or are not sized to the new channel.
TEST(GpioHandOver, ChangesThatDoNotFitAreRefused) {
    const Board board;
    const Version old(in("x", "5") + lamp("a", "1", "hold"));
    const Version next(lamp("a", "1", "hold") + lamp("b", "2", "hold"));
    const auto state = board.opened(old);
    const auto same = [](std::uint32_t point) {
        return LineChange{.kind = LineChangeKind::SAME, .old_point = point};
    };
    const std::vector<std::vector<LineChange>> wrong{
        {same(1)}, {same(1), same(7)}, {same(1), same(1)}, {same(1), same(0)}};
    for (const std::vector<LineChange>& changes : wrong) {
        EXPECT_EQ(board.hal->release_lines(old.channel(), next.channel(),
                                           changes, *state),
                  HalStatus::FAILED);
    }
    EXPECT_TRUE(board.kernel.events.empty());
    board.close(old, *state);
}

// Each half once, in their order (DI 13.5): a second half without the first
// or twice, and a first half twice, are FAILED.
TEST(GpioHandOver, EachHalfIsMadeOnce) {
    const Board board;
    const Version old(lamp("a", "1", "hold"));
    const Version next(lamp("a", "1", "hold") + in("x", "5"));
    const auto state = board.opened(old);
    EXPECT_EQ(board.request(old, next, *state), HalStatus::FAILED);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.release(old, next, *state), HalStatus::FAILED);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(board.request(old, next, *state), HalStatus::FAILED);
    EXPECT_EQ(board.held(), (Offsets{1, 5}));
    board.close(next, *state);
}

// A close between the halves releases what is held, and the chip.
TEST(GpioHandOver, ACloseAfterTheFirstHalfReleasesTheRest) {
    const Board board;
    const Version old(lamp("a", "1", "hold") + lamp("b", "2", "hold"));
    const Version next(lamp("a", "1", "hold") + in("x", "5"));
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    board.close(old, *state);
    EXPECT_EQ(board.lines_of(Kind::RELEASED), (Several{2, 1}));
}

// A refusal at each place of the second half: FAILED, and one close releases
// every line held once, kept or requested.
class GpioRequestRefused : public testing::TestWithParam<std::size_t> {};
TEST_P(GpioRequestRefused, OneCloseReleasesEveryLineOnce) {
    Board board;
    const Version old(lamp("a", "1", "hold"));
    const Version next(lamp("a", "1", "hold") + lamp("b", "2", "hold") +
                       lamp("c", "3", "safe") + in("x", "5"));
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    board.kernel
        .attempt_errors[board.kernel.attempts_made.size() + GetParam()] = EBUSY;
    ASSERT_EQ(board.request(old, next, *state), HalStatus::FAILED);
    const Offsets held = board.held();
    EXPECT_EQ(held.size(), 1 + GetParam());
    board.kernel.events.clear();
    board.close(next, *state);
    const Several released = board.lines_of(Kind::RELEASED);
    EXPECT_EQ(released.size(), held.size());
    EXPECT_EQ(Offsets(released.begin(), released.end()), held);
}
INSTANTIATE_TEST_SUITE_P(EachRequest, GpioRequestRefused,
                         testing::Range<std::size_t>(0, 3));

// A refused reconfiguration in place is a failure of the hand-over.
TEST(GpioHandOver, ARefusedReconfigurationFails) {
    const Board board;
    const InPlace each;
    const auto state = board.opened(each.old);
    ASSERT_EQ(release(board, each, *state), HalStatus::OK);
    board.line(1).config_error = EIO;
    EXPECT_EQ(request(board, each, *state), HalStatus::FAILED);
    board.close(each.next, *state);
}

// --- The state and its configurations --------------------------------------

// The state is of neither configuration (D-404, the C++ reviewer): the old
// one goes after the second half, and what the first made ready is its own.
// Under the address sanitizer a use of `old` would be reported.
TEST(GpioHandOver, TheOldConfigurationMayGo) {
    const Board board;
    auto old = std::make_unique<Version>(in("x", "5") + lamp("a", "1", "safe"));
    const Version next(lamp("a", "1", "safe") + in("x", "5") + in("y", "6"));
    const auto state = board.opened(*old);
    {
        // A copy of the new one, for the first half alone.
        const Version copy(lamp("a", "1", "safe") + in("x", "5") +
                           in("y", "6"));
        ASSERT_EQ(board.release(*old, copy, *state), HalStatus::OK);
    }
    ASSERT_EQ(board.request(*old, next, *state), HalStatus::OK);
    old.reset();
    board.line(6).high = true;
    EXPECT_EQ(board.samples(next, *state),
              (std::map<std::uint32_t, bool>{{1, false}, {2, true}}));
    EXPECT_EQ(board.write(next, *state, 0, false), HalWriteResult::OK);
    EXPECT_FALSE(board.line(1).driven);
    board.close(next, *state);
}

// Another chip under the same channel: every line is REPLACE, the old
// chip's released and the new one's requested.
TEST(GpioHandOver, AnotherChipIsHandedOver) {
    Board board;
    board.kernel.add_chip("gpiochip1", "second", 8);
    const Version old(lamp("a", "1", "hold") + in("x", "5"));
    const Version next(lamp("a", "1", "hold") + in("x", "5"), "second");
    const auto state = board.opened(old);
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    EXPECT_TRUE(board.kernel.live.empty());
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_TRUE(board.held().empty());
    EXPECT_EQ(board.kernel.held_offsets(1), (Offsets{1, 5}));
    board.close(next, *state);
}

// --- Where the channel runs (D-407) -----------------------------------------

// The placement a hand-over leaves: the old one after the first half, which
// changes nothing of the channel but its lines, and `next`'s after the
// second, which the framework places the state by (13.5).
struct Placed {
    bool helper;
    driver::PlacementReason reason;
    gpio::Bus bus;

    friend bool operator==(const Placed&, const Placed&) = default;
};

Placed placed(const Board& board, const Version& version,
              const HalChannelState& lines) {
    const driver::HalPlacement placement =
        board.hal->placement(version.channel(), lines);
    return {.helper = placement.helper,
            .reason = placement.reason,
            .bus = placement.bus};
}

// A channel of inputs on an expander, `every_cycle` and then `auto`: from
// the scan thread to a helper; and back.
TEST(GpioHandOver, TheNextScanPlacesTheChannel) {
    Board board;
    board.kernel.chip_model.at(0).bus = gpio::Bus::I2C;
    const Version scanned(in("x", "5"), "board", "every_cycle");
    const Version helped(in("x", "5"));
    const Placed on_scan{.helper = false,
                         .reason = driver::PlacementReason::SCAN_EXPLICIT,
                         .bus = gpio::Bus::I2C};
    const Placed on_helper{.helper = true,
                           .reason = driver::PlacementReason::AUTO_OFF_PLATFORM,
                           .bus = gpio::Bus::I2C};
    const auto state = board.opened(scanned);
    EXPECT_EQ(placed(board, scanned, *state), on_scan);
    ASSERT_EQ(board.release(scanned, helped, *state), HalStatus::OK);
    EXPECT_EQ(placed(board, helped, *state), on_scan);
    ASSERT_EQ(board.request(scanned, helped, *state), HalStatus::OK);
    EXPECT_EQ(placed(board, helped, *state), on_helper);
    ASSERT_EQ(board.release(helped, scanned, *state), HalStatus::OK);
    ASSERT_EQ(board.request(helped, scanned, *state), HalStatus::OK);
    EXPECT_EQ(placed(board, scanned, *state), on_scan);
    board.close(scanned, *state);
}

// The same channel moved to a chip on another bus: placed by the new chip's
// bus, with its call bound.
TEST(GpioHandOver, AnotherChipPlacesTheChannelByItsBus) {
    Board board;
    board.kernel.add_chip("gpiochip1", "second", 8);
    board.kernel.chip_model.at(1).bus = gpio::Bus::SPI;
    const Version old(in("x", "5"));
    const Version next(in("x", "5"), "second");
    const auto state = board.opened(old);
    EXPECT_EQ(placed(board, old, *state),
              (Placed{.helper = false,
                      .reason = driver::PlacementReason::AUTO_PLATFORM,
                      .bus = gpio::Bus::PLATFORM}));
    ASSERT_EQ(board.release(old, next, *state), HalStatus::OK);
    ASSERT_EQ(board.request(old, next, *state), HalStatus::OK);
    EXPECT_EQ(placed(board, next, *state),
              (Placed{.helper = true,
                      .reason = driver::PlacementReason::AUTO_OFF_PLATFORM,
                      .bus = gpio::Bus::SPI}));
    EXPECT_EQ(board.hal->placement(next.channel(), *state).call_bound_ns,
              GPIO_OFF_PLATFORM_CALL_BOUND_NS);
    board.close(next, *state);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
