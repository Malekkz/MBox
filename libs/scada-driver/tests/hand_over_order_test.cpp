// A hand-over over several local channels: every line given up is released
// before any is requested (driver interface contract 13.5; #107,
// D-404), on the test HAL, whose lines refuse a second holder as the kernel
// does. Review by a person: fail-safe output behaviour, restart behaviour.

#include "channel_end.h"
#include "hal_fixture.h"
#include "kept_lines.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scan_hosts.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::KeptLines;
using detail::LineHandOver;
using test::compile_with;
using test::HalCompiled;
using test::StepClock;
using test::TestHal;
using test::TestLines;

// A channel by its name and its output lines.
struct Lines {
    std::string channel;
    std::vector<std::uint32_t> outputs;
};
using Unit = std::vector<Lines>;
using Calls = std::vector<std::string>;

// Each channel with one device and a point `l<line>` per output, so that a
// line is kept where its channel keeps it, and new to any other channel. Its
// safe state, and its `on_shutdown`, is off; `at_start` keeps the level.
std::string tree(const Unit& unit) {
    std::string channels = "channels:\n";
    std::string outputs = "outputs:\n";
    for (const Lines& each : unit) {
        channels.append("  - protocol: modbus\n    file: drivers/modbus/")
            .append(each.channel)
            .append(".yaml\n    channel: { name: ")
            .append(each.channel)
            .append(", type: tcp }\n    devices:\n      - name: d_")
            .append(each.channel)
            .append("\n        unit_id: 1\n        points:\n");
        for (const std::uint32_t line : each.outputs) {
            const std::string number = std::to_string(line);
            channels.append("          - { name: l")
                .append(number)
                .append(", access: rw, storage: volatile, address: { line: ")
                .append(number)
                .append(", direction: output, at_start: hold } }\n");
            outputs.append("  - { name: l")
                .append(number)
                .append("_cmd, area: a, safe_state: off, kind: single, ")
                .append("target: d_")
                .append(each.channel)
                .append(".l")
                .append(number)
                .append(", no_feedback: true, on_shutdown: safe, ")
                .append("on_control_loss: { action: hold }, ")
                .append("on_generation_change: hold }\n");
        }
    }
    return channels + outputs;
}

class HandOverOrderTest : public ::testing::Test {
protected:
    [[nodiscard]] CompiledConfig compiled(const Unit& unit) {
        HalCompiled made = compile_with(hal_, tree(unit));
        EXPECT_TRUE(made.status.ok()) << made.errors;
        return std::move(made.config);
    }

    // Who ends the outputs that `next` does not serve: the driver's scan,
    // before the lines are held (D-404's step 1), or nobody yet.
    enum class Ended : std::uint8_t { BY_THE_SCAN, NOT_YET };

    // The channels of `old` open, every line high, and held as the driver
    // holds them for `next`: without the outputs that `ended` says ended.
    void hold(const Unit& old, const Unit& next,
              Ended ended = Ended::BY_THE_SCAN) {
        auto left = std::make_unique<CompiledConfig>(compiled(old));
        next_ = compiled(next);
        std::vector<LineHandOver> handovers;
        const std::vector<OutputAt> gone =
            detail::gone_lines(*left, next_, hal_, handovers);
        std::vector<OutputAt> staying = detail::served_outputs(*left);
        std::erase_if(staying, [&gone, ended](const OutputAt& place) {
            return ended == Ended::BY_THE_SCAN &&
                   std::ranges::find(gone, place) != gone.end();
        });
        kept_ = std::make_unique<KeptLines>(hal_, clock_, nullptr);
        kept_->plan(*left, staying);
        kept_->correspond(std::move(handovers));
        for (std::size_t index = 0; index < left->channels.size(); ++index) {
            std::unique_ptr<HalChannelState> state;
            ASSERT_EQ(hal_.open_channel(left->channels[index], OpenKind::START,
                                        state),
                      HalStatus::OK);
            if (kept_->plans(index) && index == given_back_) {
                // As the old generation's opener does before the hand-over.
                hal_.close_channel(left->channels[index], *state);
                kept_->hold(index, nullptr, true);
            } else if (kept_->plans(index)) {
                kept_->hold(index, std::move(state), index == gone_);
            } else {
                hal_.close_channel(left->channels[index], *state);
            }
        }
        for (TestLines::Line& line : lines_.lines) {
            line.level = true;
        }
        kept_->written([](const OutputAt&) {
            return std::optional<RawValue>(RawValue{.pattern = 1});
        });
        kept_->seeds([](const OutputAt&) {
            return std::optional<detail::OutputSeed>(detail::OutputSeed{});
        });
        kept_->drop_not_held();
        kept_->own(std::move(left));
        lines_.handover_calls.clear();
    }

    // The hand-over, `old` then destroyed; how many fell back.
    std::uint64_t hand_over() {
        kept_->hand_over(next_);
        std::uint64_t failures = 0;
        kept_->reconfigure(next_, failures);
        handed_ = kept_->take_handed();
        reopens_.assign(kept_->reopens().begin(), kept_->reopens().end());
        kept_->close();
        kept_.reset();
        return failures;
    }

    // The channels of `next` handed over, by name, in order.
    [[nodiscard]] std::vector<std::string> handed() const {
        std::vector<std::string> names;
        names.reserve(handed_.size());
        for (const KeptLines::Handed& each : handed_) {
            names.push_back(next_.channels.at(each.index).name);
        }
        return names;
    }

    [[nodiscard]] TestLines::Line& line(std::uint32_t number) {
        return lines_.lines.at(number);
    }

    // `lines`, each requested and released `times` over since the open.
    void expect_held(const std::vector<std::uint32_t>& lines,
                     std::uint32_t times) {
        for (const std::uint32_t number : lines) {
            EXPECT_TRUE(line(number).requested) << "line " << number;
            EXPECT_EQ(line(number).releases, times) << "line " << number;
        }
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    TestLines lines_;
    TestHal hal_{lines_};
    StepClock clock_;
    CompiledConfig next_;
    std::unique_ptr<KeptLines> kept_;
    std::vector<KeptLines::Handed> handed_;
    std::vector<std::size_t> reopens_;
    // The channel `hold` holds gone (D-406): with its state, or given back.
    std::optional<std::size_t> gone_;
    std::optional<std::size_t> given_back_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// A line that moves to the channel handed over before its own, and to the
// one after it: neither falls back, the lines kept are not released, and
// every release comes before the first request.
class HandOverMoveTest : public HandOverOrderTest,
                         public ::testing::WithParamInterface<bool> {};

// Line 6 of c1, or, `moved`, of c2.
Unit with_line_6(bool moved) {
    return moved ? Unit{{"c1", {5}}, {"c2", {7, 6}}}
                 : Unit{{"c1", {5, 6}}, {"c2", {7}}};
}

TEST_P(HandOverMoveTest, ALineMovesBetweenTwoChannelsWithoutAFallback) {
    hold(with_line_6(GetParam()), with_line_6(!GetParam()));
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), (std::vector<std::string>{"c1", "c2"}));
    EXPECT_TRUE(reopens_.empty());
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "release c2", "request c1", "request c2"}));
    expect_held({5, 7}, 0);
    expect_held({6}, 1);
    EXPECT_EQ(lines_.closes, 0U);
}

INSTANTIATE_TEST_SUITE_P(BothWays, HandOverMoveTest, ::testing::Bool());

TEST_F(HandOverOrderTest, TwoChannelsSwapALine) {
    hold({{"c1", {5, 6}}, {"c2", {7, 8}}}, {{"c1", {5, 8}}, {"c2", {7, 6}}});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed().size(), 2U);
    expect_held({5, 7}, 0);
    expect_held({6, 8}, 1);
}

TEST_F(HandOverOrderTest, ThreeChannelsPassTheirLinesRound) {
    hold({{"c1", {5}}, {"c2", {6}}, {"c3", {7}}},
         {{"c1", {7}}, {"c2", {5}}, {"c3", {6}}});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed().size(), 3U);
    expect_held({5, 6, 7}, 1);
}

// A channel whose device went away while its lines were held is closed
// before any request (it is a reopen's, D-351): its line is free for the
// channel that takes it.
TEST_F(HandOverOrderTest, ALineOfAChannelGoneWhileHeldIsFree) {
    hold({{"c1", {5}}, {"c2", {6, 7}}}, {{"c1", {5, 7}}, {"c2", {6}}});
    ASSERT_FALSE(HasFatalFailure());
    // c1's level is the safe one already: only c2 is written, and goes.
    kept_->written([](const OutputAt& place) {
        return std::optional<RawValue>(
            RawValue{.pattern = place.channel == 0 ? 0U : 1U});
    });
    lines_.gone_at_write = 0;
    kept_->limit_passed_before();
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c1"});
    EXPECT_EQ(reopens_, std::vector<std::size_t>{1});
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "close c2", "request c1"}));
    expect_held({5}, 0);
    expect_held({7}, 1);
}

// A channel held gone, a GONE that the scan never took (D-406): no call but
// its close, which comes before any request, so its line is free for the
// channel that takes it. A reopen, not a fallback.
TEST_F(HandOverOrderTest, AChannelHeldGoneIsClosedBeforeAnyRequest) {
    gone_ = 1;
    hold({{"c1", {5}}, {"c2", {6, 7}}}, {{"c1", {5, 7}}, {"c2", {6}}});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c1"});
    EXPECT_EQ(reopens_, std::vector<std::size_t>{1});
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "close c2", "request c1"}));
    EXPECT_EQ(lines_.last_safe_call, 0U);
    expect_held({5}, 0);
    expect_held({7}, 1);
}

// One held gone with no state, given back before the join and closed by the
// old generation's opener: no call at all, and a reopen all the same. The
// others are handed over, one of them to its line.
TEST_F(HandOverOrderTest, AChannelGivenBackGetsNoCallAndIsReopened) {
    given_back_ = 1;
    hold({{"c1", {5}}, {"c2", {6, 7}}}, {{"c1", {5, 7}}, {"c2", {6}}});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c1"});
    EXPECT_EQ(reopens_, std::vector<std::size_t>{1});
    EXPECT_EQ(lines_.handover_calls, (Calls{"release c1", "request c1"}));
    EXPECT_EQ(lines_.closes, 1U);  // the opener's
    EXPECT_EQ(lines_.last_safe_call, 0U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
    expect_held({5}, 0);
    expect_held({7}, 1);
}

// The same for a channel whose backend does not reconfigure: closed first.
TEST_F(HandOverOrderTest, ABackendThatDoesNotReconfigureIsClosedFirst) {
    hold({{"c1", {5}}, {"c2", {6}}}, {{"c1", {5}}, {"c2", {6}}});
    ASSERT_FALSE(HasFatalFailure());
    lines_.not_reconfiguring = true;
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(lines_.handover_calls, (Calls{"close c1", "close c2"}));
    EXPECT_EQ(reopens_, (std::vector<std::size_t>{0, 1}));
}

// No cascade (the SCADA review of the 107-g3c plan): a channel whose first
// half fails is closed at once, so the channel that takes a line of it is
// handed over all the same. One fallback.
TEST_F(HandOverOrderTest, AFailedReleaseDoesNotFailItsNeighbour) {
    hold({{"c1", {5, 6}}, {"c2", {7}}}, {{"c1", {5}}, {"c2", {7, 6}}});
    ASSERT_FALSE(HasFatalFailure());
    lines_.failing_release_of = "c1";
    EXPECT_EQ(hand_over(), 1U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c2"});
    EXPECT_EQ(reopens_, std::vector<std::size_t>{0});
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "close c1", "release c2", "request c2"}));
    expect_held({7}, 0);
    expect_held({6}, 1);
    EXPECT_EQ(line(5).releases, 1U);
}

// A second half that fails part way: its one close releases the lines it
// kept and those it had requested, each once, and the other is handed over.
TEST_F(HandOverOrderTest, AFailedRequestIsClosedWithEveryLineItHolds) {
    hold({{"c1", {5, 6}}, {"c2", {7}}}, {{"c1", {5}}, {"c2", {7, 6, 8}}});
    ASSERT_FALSE(HasFatalFailure());
    lines_.failing_reconfigure_of = "c2";
    EXPECT_EQ(hand_over(), 1U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c1"});
    EXPECT_EQ(reopens_, std::vector<std::size_t>{1});
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_FALSE(line(6).requested || line(7).requested || line(8).requested);
    EXPECT_EQ(line(7).releases, 1U);  // kept until the close
    EXPECT_EQ(line(6).releases, 2U);  // by c1, then by the close
    EXPECT_EQ(line(8).releases, 0U);  // never requested
    expect_held({5}, 0);
}

// One end write for each output removed, never two (SCADA's review of PR
// 671). Those the scan ended already are written no more here: line 6, which
// c1 gives to c2, and line 8, of a channel that is gone. `last_safe_call`
// is the number of the last `set_safe_state` made, 0 for none.
TEST_F(HandOverOrderTest, AnOutputTheScanEndedIsNotWrittenAgain) {
    hold({{"c1", {5, 6}}, {"c2", {7}}, {"c3", {8}}},
         {{"c1", {5}}, {"c2", {7, 6}}});
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), (std::vector<std::string>{"c1", "c2"}));
    EXPECT_EQ(lines_.last_safe_call, 0U);
}

// One not ended yet is written here, once, before its channel is closed,
// and no more by the close and the end of the hand-over that follow.
TEST_F(HandOverOrderTest, AnOutputNotEndedYetIsWrittenOnce) {
    hold({{"c1", {5}}, {"c2", {7, 8}}}, {{"c1", {5}}}, Ended::NOT_YET);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "close c2", "request c1"}));
    EXPECT_EQ(line(7).safe_writes, 1U);
    EXPECT_EQ(line(8).safe_writes, 1U);
    EXPECT_FALSE(line(7).level || line(8).level);  // their `on_shutdown`
    EXPECT_EQ(line(5).safe_writes, 0U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_close_call);
    EXPECT_EQ(lines_.calls_after_close, 0U);
}

// The line of a channel that is gone, taken by one that stays (the C++
// review of PR 671): its `on_shutdown`, then the close that frees it, then
// the request.
TEST_F(HandOverOrderTest, ALineOfARemovedChannelEndsBeforeItIsTaken) {
    hold({{"c1", {5}}, {"c2", {7}}}, {{"c1", {5, 7}}}, Ended::NOT_YET);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(hand_over(), 0U);
    EXPECT_EQ(handed(), std::vector<std::string>{"c1"});
    EXPECT_EQ(line(7).safe_writes, 1U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_close_call);
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.handover_calls,
              (Calls{"release c1", "close c2", "request c1"}));
    EXPECT_FALSE(line(7).level);
    expect_held({5}, 0);
    expect_held({7}, 1);
}

// A hand-over that ends between its halves leaves nothing held: one close
// after the first releases what it kept.
TEST_F(HandOverOrderTest, ACloseAfterTheFirstHalfReleasesTheRest) {
    const CompiledConfig old = compiled({{"c1", {5, 6}}});
    const CompiledConfig next = compiled({{"c1", {5}}});
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal_.open_channel(old.channels.at(0), OpenKind::START, state),
              HalStatus::OK);
    std::vector<LineChange> changes(1);
    hal_.classify_change(old.channels.at(0), next.channels.at(0), changes);
    ASSERT_EQ(hal_.release_lines(old.channels.at(0), next.channels.at(0),
                                 changes, *state),
              HalStatus::OK);
    EXPECT_FALSE(line(6).requested);
    EXPECT_TRUE(line(5).requested);
    hal_.close_channel(old.channels.at(0), *state);
    EXPECT_FALSE(line(5).requested);
    EXPECT_EQ(line(5).releases, 1U);
    EXPECT_EQ(line(6).releases, 1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
