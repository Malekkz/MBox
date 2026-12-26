// The lines held across a generation change (kept_lines.h; driver interface
// contract 13.5, configuration schemas 13.5 G6; #107, D-355), on the test
// HAL.

#include "kept_lines.h"

#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scan_hosts.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace scada::driver {
namespace {

using detail::KeptLines;
using test::compile_with;
using test::HalCompiled;
using test::StepClock;
using test::TestHal;
using test::TestLines;

constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::uint32_t HORN_LINE = 6;
const OutputAt LAMP{.channel = 0, .device = 0, .output = 0};
const OutputAt HORN{.channel = 0, .device = 0, .output = 1};
constexpr RawValue HIGH{.pattern = 1};

// The safe state of both is off; the lamp's on_shutdown is safe, the horn's
// hold. The lamp's at_start would switch it on.
std::string tree() {
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: safe } }\n"
               "          - { name: horn, access: rw, storage: volatile, "
               "address: { line: 6, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: hold }, on_generation_change: hold }\n"
           "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.horn, no_feedback: true, on_shutdown: hold, "
           "on_control_loss: { action: hold }, on_generation_change: hold }\n";
}

class KeptLinesTest : public ::testing::Test {
protected:
    void SetUp() override {
        kept_ = std::make_unique<KeptLines>(hal_, clock_, nullptr);
        next_ = compiled();
    }

    [[nodiscard]] CompiledConfig compiled() {
        HalCompiled made = compile_with(hal_, tree());
        EXPECT_TRUE(made.status.ok()) << made.errors;
        return std::move(made.config);
    }

    // The channel open with both lines high, held with both outputs, the
    // value last written being `written`.
    void hold(const std::optional<RawValue>& written = HIGH) {
        auto left = std::make_unique<CompiledConfig>(compiled());
        ASSERT_EQ(left->channels.size(), 1U);
        std::unique_ptr<HalChannelState> state;
        ASSERT_EQ(hal_.open_channel(left->channels.front(), state),
                  HalStatus::OK);
        lines_.lines[LAMP_LINE].level = true;
        lines_.lines[HORN_LINE].level = true;
        lines_.lines[LAMP_LINE].safe_writes = 0;
        const std::array<OutputAt, 2> staying{LAMP, HORN};
        kept_->plan(staying, 1);
        ASSERT_TRUE(kept_->plans(0));
        ASSERT_FALSE(kept_->plans(1));
        kept_->hold(0, std::move(state));
        kept_->written([&written](const OutputAt&) { return written; });
        kept_->drop_not_held();
        kept_->own(std::move(left));
        ASSERT_FALSE(kept_->empty());
    }

    [[nodiscard]] const OutputFailSafe& next_keys(const OutputAt& place) const {
        return next_.channels.at(0)
            .devices.at(0)
            .outputs.at(place.output)
            .fail_safe;
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    TestLines lines_;
    TestHal hal_{lines_};
    StepClock clock_;
    CompiledConfig next_;
    std::unique_ptr<KeptLines> kept_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// Held and closed again, no line is written, whatever `at_start` says.
TEST_F(KeptLinesTest, AnOutputThatStaysIsReopenedAtItsLevel) {
    hold();
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::LEVEL);
    EXPECT_EQ(next_keys(LAMP).start_level.pattern, 1U);
    EXPECT_EQ(next_keys(HORN).at_start, AtStart::LEVEL);
    kept_->close();
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);  // once
}

// Nothing was written: the line is left as it is, never its `at_start`.
TEST_F(KeptLinesTest, AnOutputNeverWrittenIsReopenedWithHold) {
    hold(std::nullopt);
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::HOLD);
}

// G6: safe once, whatever on_shutdown and on_generation_change say, and the
// reopen is at the safe level.
TEST_F(KeptLinesTest, TheLimitWritesTheSafeValueOnce) {
    hold();
    kept_->limit_passed();
    kept_->limit_passed();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_.lines[HORN_LINE].level);
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(HORN).at_start, AtStart::LEVEL);
    EXPECT_EQ(next_keys(HORN).start_level.pattern, 0U);
}

// The limit passed while the scan still had the lines: what it did not get
// to write is written here, and what it wrote is not written again.
TEST_F(KeptLinesTest, ALimitPassedBeforeTheHoldWritesWhatIsNotSafeYet) {
    hold();
    kept_->limit_passed_before();
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_.lines[HORN_LINE].level);
}

TEST_F(KeptLinesTest, ALimitPassedBeforeTheHoldWritesNothingTwice) {
    hold(RawValue{.pattern = 0});
    kept_->limit_passed_before();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 0U);
}

// A configuration that no longer has an output after all: it ends before
// its line is released, the others are not written.
TEST_F(KeptLinesTest, AnOutputGoneAfterAllEndsAtTheClose) {
    hold();
    next_.channels.at(0).devices.at(0).outputs.erase(
        next_.channels.at(0).devices.at(0).outputs.begin());
    kept_->hand_over(next_);
    kept_->close();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 0U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_close_call);
    EXPECT_EQ(lines_.calls_after_close, 0U);
}

// No configuration follows: each output takes its on_shutdown, then the
// lines are released.
TEST_F(KeptLinesTest, TheDestructorEndsEveryOutput) {
    hold();
    kept_.reset();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 0U);  // hold
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_close_call);
}

// The device goes away while its lines are held (D-351): the first write
// finds it, nothing more is sent to it but the close, and each line is
// opened again as it is then found.
TEST_F(KeptLinesTest, AChannelGoneWhileHeldIsNotWrittenAgain) {
    hold();
    const std::uint32_t calls = lines_.calls;
    lines_.gone.store(true);
    kept_->limit_passed();
    EXPECT_EQ(lines_.calls, calls + 1);
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::HOLD);
    EXPECT_EQ(next_keys(HORN).at_start, AtStart::HOLD);
    kept_->close();
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
}

// A channel that was not open has no line to hold.
TEST_F(KeptLinesTest, AChannelNeverOpenIsNotHeld) {
    const std::array<OutputAt, 1> staying{LAMP};
    kept_->plan(staying, 1);
    kept_->drop_not_held();
    EXPECT_TRUE(kept_->empty());
    kept_->own(std::make_unique<CompiledConfig>(compiled()));
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::SAFE);  // its own
}

}  // namespace
}  // namespace scada::driver
