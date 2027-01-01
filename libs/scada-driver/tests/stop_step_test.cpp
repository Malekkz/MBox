// The stop step of local outputs (driver interface contract 13.4; #287
// slice 287-d2, D-274) on the test HAL: on_shutdown safe and release
// written, hold left alone, every line opened as hold, an output its
// backend holds or with write_limits not written and logged, a channel
// that does not open, no channel, a disabled channel, and the 5 s bound.
// Conformance test 38's framework rows for the stop step.

#include "stop_step.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/transport.h"
#include "scan_hosts.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::run_stop_step;
using detail::STOP_STEP_BOUND_NS;
using detail::StopStepReport;
using test::compile_with;
using test::HalCompiled;
using test::StepClock;
using test::TestHal;
using test::TestLines;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::uint32_t HORN_LINE = 6;
constexpr std::chrono::seconds WAIT{30};

// The lamp's on_shutdown is safe (off), the horn's hold; the horn is
// requested `at_start: safe`, which the step must not apply.
std::string tree(std::string_view lamp_keys = "",
                 std::string_view channel = "c1") {
    std::string text = test::one_device(
        "          - { name: button, address: { line: 3, direction: input } "
        "}\n"
        "          - { name: lamp, access: rw, storage: volatile, " +
        std::string(lamp_keys) +
        "address: { line: 5, direction: output, at_start: hold } }\n"
        "          - { name: horn, access: rw, storage: volatile, "
        "address: { line: 6, direction: output, at_start: safe } }\n");
    if (channel != "c1") {
        const std::size_t place = text.find("name: c1");
        text.replace(place, std::string_view("name: c1").size(),
                     "name: " + std::string(channel));
    }
    return text +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: hold }, on_generation_change: hold }\n"
           "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.horn, no_feedback: true, on_shutdown: hold, "
           "on_control_loss: { action: hold }, on_generation_change: hold }\n";
}

class Lines {
public:
    void add(std::string line) {
        const std::scoped_lock lock(mutex_);
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> snapshot() {
        const std::scoped_lock lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

class LinesSink final : public LogSink {
public:
    explicit LinesSink(Lines& lines) : lines_(&lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        // The level first, as the journal's PRIORITY number.
        std::string line = "L" +
                           std::to_string(static_cast<int>(record.level)) +
                           "|" + std::string(record.message);
        for (const LogField& field : record.fields) {
            line.append("|").append(field.key).append("=").append(field.value);
        }
        lines_->add(std::move(line));
        return {};
    }

private:
    Lines* lines_;
};

std::size_t count_with(const std::vector<std::string>& lines,
                       std::string_view part) {
    std::size_t count = 0;
    for (const std::string& line : lines) {
        if (line.find(part) != std::string::npos) {
            ++count;
        }
    }
    return count;
}

// A clock that moves by `step_ns` at each monotonic read, as a slow open
// would make it.
class MovingClock final : public Clock {
public:
    explicit MovingClock(std::int64_t step_ns) noexcept : step_ns_(step_ns) {}
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        now_ns_ += step_ns_;
        return now_ns_;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return now_ns_;
    }

private:
    std::int64_t step_ns_;
    mutable std::int64_t now_ns_ = 1'000'000'000;
};

// The step's exit status fails after a configuration was loaded.
bool fails(const StopStepReport& report) {
    detail::StepLoad loaded;
    loaded.source = detail::StepLoad::Source::RUNNING;
    return detail::step_failed(loaded, report);
}

class StopStepTest : public ::testing::Test {
protected:
    void SetUp() override {
        Result<Logger> made = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(32);
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
        compile("");
    }

    void compile(std::string_view lamp_keys) {
        HalCompiled compiled = compile_with(hal_, tree(lamp_keys));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
    }

    // Both output lines found high, as the process left them.
    void lines_high() {
        lines_hal_.lines[LAMP_LINE].level = true;
        lines_hal_.lines[HORN_LINE].level = true;
    }

    StopStepReport run(const Clock& clock) {
        return run_stop_step(hal_, config_, clock, queue_.get(),
                             [this](std::int64_t wait_ns) { waits(wait_ns); });
    }

    // The step's wait between two tries: the clock moves by it, and at the
    // wait `clears_at_` whatever made the tries fail is over.
    void waits(std::int64_t wait_ns) {
        clock_.advance(wait_ns);
        if (++waits_ == clears_at_) {
            lines_hal_.failing_open = false;
            lines_hal_.unusable = false;
        }
    }

    std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    [[nodiscard]] CompiledOutput& lamp_cmd() {
        return config_.channels.at(0).devices.at(0).outputs.at(0);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive, named as in the other scan fixtures
    TestLines lines_hal_;
    TestHal hal_{lines_hal_};
    CompiledConfig config_;
    StepClock clock_;
    int waits_ = 0;
    int clears_at_ = 0;  // 0: never
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// on_shutdown safe gives the safe level through set_safe_state; hold is
// left as found; the channel is opened once and closed once (13.4).
TEST_F(StopStepTest, OnShutdownSafeIsWrittenAndHoldIsLeftAlone) {
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.channels, 1U);
    EXPECT_EQ(report.opened, 1U);
    EXPECT_EQ(report.written, 1U);
    EXPECT_EQ(report.not_written, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_GT(lines_hal_.last_safe_call, 0U);
    EXPECT_EQ(count_with(logged(), "io-safe-done"), 1U);
}

// D-334: the lines of a disabled device are not in the open, so the step
// writes nothing to them and logs nothing about them.
TEST_F(StopStepTest, ADisabledDeviceOfAnEnabledChannelIsSkipped) {
    config_.channels.at(0).devices.at(0).enabled = false;
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.channels, 1U);
    EXPECT_EQ(report.opened, 0U);  // nothing to write (D-411)
    EXPECT_EQ(report.written + report.not_written + report.held, 0U);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_EQ(count_with(logged(), "lamp_cmd"), 0U);
}

// `on_shutdown: hold` is "not touched" (CS B.4; the committee's Q3 on
// 107-g3, D-411): the horn's line, left an input by a reset, stays one. Its
// neighbour is requested and written.
TEST_F(StopStepTest, TheLineOfAHoldOutputIsNotRequested) {
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.written, 1U);
    EXPECT_FALSE(lines_hal_.lines[HORN_LINE].output);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].output);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
}

// Nor is that of an output the step may not write.
TEST_F(StopStepTest, TheLineOfAnOutputNotCarriedOutIsNotRequested) {
    lines_hal_.holds_outputs = true;
    compile("");
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.held, 1U);
    EXPECT_EQ(lines_hal_.opens, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].output);
    EXPECT_FALSE(lines_hal_.lines[HORN_LINE].output);
}

// A channel whose outputs are all `on_shutdown: hold` is not opened, so one
// whose open would be FAILED at every try, as of a channel refused on this
// unit, costs none of the bound and is no failure (13.4; D-411).
TEST_F(StopStepTest, AChannelWithNothingToWriteIsNotOpened) {
    lamp_cmd().fail_safe.on_shutdown = FailSafeAction::HOLD;
    lines_hal_.failing_open = true;
    const std::int64_t began = clock_.monotonic_ns();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.channels, 1U);
    EXPECT_EQ(lines_hal_.opens, 0U);
    EXPECT_EQ(lines_hal_.closes, 0U);
    EXPECT_EQ(waits_, 0);
    EXPECT_EQ(clock_.monotonic_ns(), began);
    EXPECT_FALSE(fails(report));
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "io-safe-channel"), 0U);
    EXPECT_EQ(count_with(lines, "io-safe-not-carried-out"), 0U);
    EXPECT_EQ(count_with(lines,
                         "io-safe-done|WRITTEN=0|NOT_CARRIED_OUT=0|"
                         "CHANNELS_NOT_SERVED=0|CHANNELS_REFUSED=0|"
                         "CHANNELS_ABSENT=0"),
              1U);
}

// Nor is one with inputs only, absent or not; the other channel is written
// as without it.
TEST_F(StopStepTest, AnInputsOnlyChannelIsNotOpened) {
    HalCompiled inputs = compile_with(hal_, tree("", "c2"));
    ASSERT_TRUE(inputs.status.ok()) << inputs.errors;
    inputs.config.channels.at(0).devices.at(0).outputs.clear();
    config_.channels.insert(config_.channels.begin(),
                            std::move(inputs.config.channels.at(0)));
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.channels, 2U);
    EXPECT_EQ(report.opened, 1U);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(report.written, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_FALSE(fails(report));
}

// Nor is one a failure when the bound has passed.
TEST_F(StopStepTest, NothingToWriteAfterTheBoundIsNoFailure) {
    lamp_cmd().fail_safe.on_shutdown = FailSafeAction::HOLD;
    const MovingClock slow(STOP_STEP_BOUND_NS * 2);
    const StopStepReport report = run(slow);
    EXPECT_EQ(report.not_begun, 0U);
    EXPECT_FALSE(fails(report));
}

// No output's `at_start` is applied: the horn's `at_start: safe` would
// drive it low at the open, and its on_shutdown is hold, so the step must
// leave it high.
TEST_F(StopStepTest, NoOutputsAtStartIsApplied) {
    ASSERT_EQ(
        config_.channels.at(0).devices.at(0).outputs.at(1).fail_safe.at_start,
        AtStart::SAFE);
    lines_high();
    (void)run(clock_);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);
}

// on_shutdown release writes the release order (CS 7.4), from the one
// fail-safe table.
TEST_F(StopStepTest, OnShutdownReleaseWritesTheReleaseOrder) {
    CompiledOutput& lamp = lamp_cmd();
    lamp.fail_safe.on_shutdown = FailSafeAction::RELEASE;
    lamp.fail_safe.release = OrderChoice{.list = OrderList::ON};
    lines_hal_.lines[LAMP_LINE].level = false;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.written, 1U);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
}

// An output its backend holds (W1) gets nothing, and the step logs it as
// not carried out (the SCADA review of the 287-d plan, E).
TEST_F(StopStepTest, AHeldOutputIsNotWrittenAndIsLogged) {
    lines_hal_.holds_outputs = true;
    compile("");
    ASSERT_FALSE(lamp_cmd().held.empty());
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.held, 1U);
    EXPECT_EQ(report.written, 0U);
    EXPECT_FALSE(fails(report));  // by design, so not a failed step
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "io-safe-not-carried-out|OUTPUT=lamp_cmd"), 1U);
}

// An output with write_limits is skipped and logged: the budget the
// process kept ended with it (C; the crash-path gap the PR names).
TEST_F(StopStepTest, ALimitedOutputIsNotWrittenAndIsLogged) {
    compile("write_limits: { max_per_day: 10 }, ");
    lines_high();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.limited, 1U);
    EXPECT_EQ(report.written, 0U);
    EXPECT_FALSE(fails(report));
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines,
                         "io-safe-not-carried-out|OUTPUT=lamp_cmd|"
                         "REASON=it has write_limits"),
              1U);
}

// A refused write is counted and logged at ERROR with its result; the
// channel is still closed.
TEST_F(StopStepTest, ARefusedWriteIsCountedAndLogged) {
    lines_high();
    lines_hal_.refusing_writes = 1;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.not_written, 1U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(count_with(logged(),
                         "io-safe-write-failed|OUTPUT=lamp_cmd|"
                         "RESULT=refused"),
              1U);
}

// A channel that does not open is logged with its state and never closed
// (13.5's strong guarantee); nothing is written.
TEST_F(StopStepTest, AChannelThatDoesNotOpenIsLoggedAndNotClosed) {
    lines_hal_.failing_open = true;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.not_opened, 1U);
    EXPECT_EQ(report.written, 0U);
    EXPECT_EQ(report.not_written, 1U);  // the lamp's; the horn's is hold
    EXPECT_TRUE(fails(report));
    EXPECT_EQ(count_with(logged(), "io-safe-write-failed|OUTPUT=lamp_cmd"), 1U);
    EXPECT_EQ(lines_hal_.closes, 0U);
    EXPECT_EQ(count_with(logged(), "io-safe-channel|CHANNEL=c1|STATE=failed"),
              1U);
}

// An absent chip is final (the committee on #525; D-351): it is not tried
// again, and it is no failure: no line of it is on the unit, so its outputs
// are not logged as writes that failed. One WARNING for the channel, and
// the end's record counts it apart from the channels not served.
TEST_F(StopStepTest, AnAbsentChannelIsFinalAndNoFailure) {
    lines_hal_.absent = true;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(waits_, 0);  // final: a missing chip does not come back
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(report.absent, 1U);
    EXPECT_EQ(report.not_opened, 0U);
    EXPECT_EQ(report.not_written, 0U);
    EXPECT_FALSE(fails(report));
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "io-safe-write-failed"), 0U);
    EXPECT_EQ(count_with(lines,
                         "L4|channel not served by the stop step|"
                         "MESSAGE_ID=io-safe-channel|CHANNEL=c1|"
                         "STATE=absent"),
              1U);
    EXPECT_EQ(count_with(lines,
                         "CHANNELS_NOT_SERVED=0|CHANNELS_REFUSED=0|"
                         "CHANNELS_ABSENT=1"),
              1U);
}

// A channel its configuration asks what the unit cannot serve (REFUSED,
// #675): tried once, never again, and a failure at once, with a record for
// each output it should have written.
TEST_F(StopStepTest, ARefusedChannelFailsAfterOneTry) {
    lines_high();
    lines_hal_.refused = true;
    const std::int64_t begun = clock_.monotonic_ns();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(waits_, 0);
    EXPECT_EQ(clock_.monotonic_ns(), begun);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(report.not_opened, 1U);
    EXPECT_EQ(report.refused, 1U);
    EXPECT_EQ(report.absent, 0U);
    EXPECT_EQ(report.not_written, 1U);
    EXPECT_TRUE(fails(report));
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines,
                         "L3|channel not served by the stop step|"
                         "MESSAGE_ID=io-safe-channel|CHANNEL=c1|"
                         "STATE=refused"),
              1U);
    EXPECT_EQ(count_with(lines,
                         "io-safe-write-failed|OUTPUT=lamp_cmd|"
                         "RESULT=not_written"),
              1U);
    EXPECT_EQ(count_with(lines,
                         "CHANNELS_NOT_SERVED=1|CHANNELS_REFUSED=1|"
                         "CHANNELS_ABSENT=0"),
              1U);
}

// FAILED stays a reason to try again (D-354): only REFUSED is final.
TEST_F(StopStepTest, ABusyLineIsStillRetriedWithinTheBound) {
    lines_high();
    lines_hal_.failing_opens = 2;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(waits_, 2);
    EXPECT_EQ(lines_hal_.opens, 3U);
    EXPECT_EQ(report.written, 1U);
    EXPECT_EQ(report.refused, 0U);
    EXPECT_FALSE(fails(report));
}

// A state set with a FAILED open is closed all the same, and nothing is
// written to it (the systems review of PR 360).
TEST_F(StopStepTest, AStateSetWithAFailedOpenIsClosedAndNotWritten) {
    lines_high();
    lines_hal_.failing_open_with_state = true;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(report.not_opened, 1U);
    EXPECT_EQ(report.written, 0U);
    EXPECT_GT(lines_hal_.closes, 0U);
    EXPECT_EQ(lines_hal_.closes, lines_hal_.opens);  // each try's
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].requested);
}

// A line another process still holds (a FAILED open): tried again, and
// written once it is free; no record but the last (D-354).
TEST_F(StopStepTest, ALineHeldAtFirstIsWrittenOnceItIsFree) {
    lines_high();
    lines_hal_.failing_open = true;
    clears_at_ = 3;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(waits_, 3);
    EXPECT_EQ(report.written, 1U);
    EXPECT_EQ(report.not_written + report.not_opened, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(count_with(logged(), "io-safe-channel"), 0U);
}

// A blocked bus (NOT_WRITTEN): the write is tried again on the lines still
// held, which are released once, after it.
TEST_F(StopStepTest, ABlockedWriteIsTriedAgainOnTheOpenChannel) {
    lines_high();
    lines_hal_.unusable = true;
    clears_at_ = 2;
    const StopStepReport report = run(clock_);
    EXPECT_EQ(waits_, 2);
    EXPECT_EQ(report.written, 1U);
    EXPECT_EQ(report.not_written, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_LT(lines_hal_.last_safe_call, lines_hal_.last_close_call);
    EXPECT_EQ(count_with(logged(), "io-safe-write-failed"), 0U);
}

// A try that fails before it touches a line (FAILED, no result set) is not
// read as the OK of the try before (D-411): the horn, left by the first try,
// is written by the third, and counted once.
TEST_F(StopStepTest, AFailedTryNeverReadsAsTheLastTrysOk) {
    std::string both = tree();
    constexpr std::string_view HOLDS = "on_shutdown: hold";
    both.replace(both.find(HOLDS), HOLDS.size(), "on_shutdown: safe");
    config_ = compile_with(hal_, both).config;
    lines_high();
    lines_hal_.failed_at_write = 1;  // the first try: the horn not known
    std::uint32_t tries = 1;
    const StopStepReport report = run_stop_step(
        hal_, config_, clock_, queue_.get(), [&](std::int64_t wait_ns) {
            clock_.advance(wait_ns);
            lines_hal_.failing_safe = ++tries == 2 ? 1U : 0U;
        });
    EXPECT_EQ(tries, 3U);
    EXPECT_EQ(report.written, 2U);
    EXPECT_EQ(report.not_written, 0U);
    EXPECT_FALSE(lines_hal_.lines[HORN_LINE].level);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 1U);
}

// The tries end at the 5 s bound: one record per output, and the lines are
// released.
TEST_F(StopStepTest, TheTriesEndAtTheBound) {
    lines_high();
    lines_hal_.unusable = true;
    const std::int64_t begun = clock_.monotonic_ns();
    const StopStepReport report = run(clock_);
    EXPECT_EQ(clock_.monotonic_ns() - begun, STOP_STEP_BOUND_NS);
    EXPECT_EQ(report.written, 0U);
    EXPECT_EQ(report.not_written, 1U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(count_with(logged(),
                         "io-safe-write-failed|OUTPUT=lamp_cmd|"
                         "RESULT=not_written"),
              1U);
}

// A refusal is final.
TEST_F(StopStepTest, ARefusedWriteIsNotTriedAgain) {
    lines_hal_.refusing_writes = 2;
    (void)run(clock_);
    EXPECT_EQ(waits_, 0);
    EXPECT_EQ(lines_hal_.refusing_writes, 1U);
}

// 13.4: the exit status fails when nothing was loaded or an output was not
// written, and not for an output that cannot be carried out at all.
TEST(StopStepStatus, FailsForNothingLoadedOrAnOutputNotWritten) {
    using detail::step_failed;
    using detail::StepLoad;
    StepLoad loaded;
    EXPECT_TRUE(step_failed(loaded, {}));  // NOTHING
    for (const StepLoad::Source source :
         {StepLoad::Source::RUNNING, StepLoad::Source::GENERATION,
          StepLoad::Source::ACTIVE, StepLoad::Source::NO_FILE}) {
        loaded.source = source;
        EXPECT_FALSE(step_failed(loaded, {}));
    }
    EXPECT_FALSE(step_failed(loaded, {.written = 3, .held = 1, .limited = 1}));
    EXPECT_TRUE(step_failed(loaded, {.written = 3, .not_written = 1}));
    EXPECT_TRUE(step_failed(loaded, {.out_of_memory = true}));
}

// No channel: nothing is opened and nothing written (13.4 "exits 0 when
// scada-io has no channel"); a disabled channel is not opened either.
TEST_F(StopStepTest, NoChannelAndADisabledChannelDoNothing) {
    config_.channels.at(0).enabled = false;
    StopStepReport report = run(clock_);
    EXPECT_EQ(report.channels, 0U);
    EXPECT_EQ(lines_hal_.opens, 0U);
    config_.channels.clear();
    report = run(clock_);
    EXPECT_EQ(report.channels, 0U);
    EXPECT_EQ(report.written, 0U);
    EXPECT_EQ(lines_hal_.opens, 0U);
}

// The bound (13.4, 5 s): a channel is not begun once it has passed, and
// is logged. The clock moves 3 s at each read: the first channel begins
// at 3 s, the second would at 6 s.
TEST_F(StopStepTest, NoChannelIsBegunAfterTheBound) {
    HalCompiled second = compile_with(hal_, tree("", "c2"));
    ASSERT_TRUE(second.status.ok()) << second.errors;
    config_.channels.push_back(std::move(second.config.channels.at(0)));
    lines_high();
    const MovingClock slow(STOP_STEP_BOUND_NS * 3 / 5);
    const StopStepReport report = run(slow);
    EXPECT_EQ(report.channels, 2U);
    EXPECT_EQ(report.opened, 1U);
    EXPECT_EQ(report.not_begun, 1U);
    EXPECT_EQ(report.not_written, 1U);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(count_with(logged(),
                         "io-safe-channel|CHANNEL=c2|"
                         "STATE=bound_passed"),
              1U);
}

// Nothing loaded is one ERROR record that names its case and says no
// safe state was applied; a choice made is one NOTICE (D-274).
TEST_F(StopStepTest, TheLoadIsLoggedWithItsCase) {
    detail::StepLoad nothing;
    nothing.case_name = "observe_refused";
    nothing.reason = "the generation is not running";
    detail::log_step_load(nothing, queue_.get(), clock_);
    detail::StepLoad active;
    active.source = detail::StepLoad::Source::ACTIVE;
    active.running_unusable = "version";
    detail::log_step_load(active, queue_.get(), clock_);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines,
                         "L3|stop step: no configuration loaded, no output's "
                         "safe state was applied|"
                         "MESSAGE_ID=io-safe-not-loaded|"
                         "CASE=observe_refused|"
                         "REASON=the generation is not running"),
              1U);
    EXPECT_EQ(count_with(lines,
                         "L5|stop step: configuration chosen|"
                         "MESSAGE_ID=io-safe-loaded|SOURCE=active"),
              1U);
    EXPECT_EQ(count_with(lines, "io-safe-running-unusable"), 1U);
    EXPECT_EQ(count_with(lines, "REASON=version"), 1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
