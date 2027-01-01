// The lines held across a generation change (kept_lines.h; driver interface
// contract 13.5, configuration schemas 13.5 G6; #107, D-355), on the test
// HAL.

#include "kept_lines.h"

#include "channel_end.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scan_hosts.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::gone_lines;
using detail::KeptLines;
using detail::LineHandOver;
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

constexpr std::chrono::seconds WAIT{30};
constexpr std::size_t LOG_SLOTS = 16;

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
        std::string line(record.message);
        for (const LogField& field : record.fields) {
            line.append("|").append(field.key).append("=").append(field.value);
        }
        lines_->add(std::move(line));
        return {};
    }

private:
    Lines* lines_;
};

// The lines that hold every one of `parts`.
std::size_t count_with(const std::vector<std::string>& lines,
                       const std::vector<std::string>& parts) {
    return static_cast<std::size_t>(
        std::ranges::count_if(lines, [&parts](const std::string& line) {
            return std::ranges::all_of(parts, [&line](const std::string& part) {
                return line.find(part) != std::string::npos;
            });
        }));
}

class KeptLinesTest : public ::testing::Test {
protected:
    void SetUp() override {
        kept_ = std::make_unique<KeptLines>(hal_, clock_, nullptr);
        next_ = compiled();
    }

    // From here on `kept_`, which holds nothing yet, logs; `logged` has it.
    void log() {
        Result<Logger> made =
            Logger::create(std::make_unique<LinesSink>(log_lines_),
                           {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue =
            logger_->make_queue(LOG_SLOTS);
        ASSERT_TRUE(queue.ok());
        kept_ = std::make_unique<KeptLines>(hal_, clock_, queue.value());
    }

    [[nodiscard]] std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return log_lines_.snapshot();
    }

    [[nodiscard]] CompiledConfig compiled() {
        HalCompiled made = compile_with(hal_, tree());
        EXPECT_TRUE(made.status.ok()) << made.errors;
        return std::move(made.config);
    }

    // The channel open with both lines high, held with both outputs, the
    // value last written being `written`; without `own` the configuration
    // stays `left_`'s, as between the driver's `keep` and `own`. `gone`:
    // held as gone (D-406).
    void hold(const std::optional<RawValue>& written = HIGH, bool own = true,
              bool gone = false) {
        auto left = std::make_unique<CompiledConfig>(compiled());
        ASSERT_EQ(left->channels.size(), 1U);
        std::unique_ptr<HalChannelState> state;
        ASSERT_EQ(
            hal_.open_channel(left->channels.front(), OpenKind::START, state),
            HalStatus::OK);
        lines_.lines[LAMP_LINE].level = true;
        lines_.lines[HORN_LINE].level = true;
        lines_.lines[LAMP_LINE].safe_writes = 0;
        const std::array<OutputAt, 2> staying{LAMP, HORN};
        kept_->plan(*left, staying);
        ASSERT_TRUE(kept_->plans(0));
        ASSERT_FALSE(kept_->plans(1));
        kept_->hold(0, std::move(state), gone);
        kept_->written([&written](const OutputAt&) { return written; });
        // Each output's target as the scan left it: its seed (D-404).
        kept_->seeds([](const OutputAt&) {
            return std::optional<detail::OutputSeed>(detail::OutputSeed{});
        });
        kept_->drop_not_held();
        left_ = std::move(left);
        ASSERT_FALSE(kept_->empty());
        if (own) {
            kept_->own(std::move(left_));
        }
    }

    // The lines the next configuration (the same file) takes over, as the
    // driver gives them at the load (D-404).
    void correspond() {
        std::vector<LineHandOver> handovers;
        EXPECT_TRUE(gone_lines(next_, next_, hal_, handovers).empty());
        kept_->correspond(std::move(handovers));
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
    Lines log_lines_;
    std::unique_ptr<Logger> logger_;
    CompiledConfig next_;
    std::unique_ptr<CompiledConfig> left_;
    std::unique_ptr<KeptLines> kept_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// Handed over (D-404): the state goes to the next generation's channel,
// with nothing written, closed or released, and no `at_start` set.
TEST_F(KeptLinesTest, AChannelThatStaysIsHandedOverAtItsLevels) {
    hold();
    correspond();
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::SAFE);  // as compiled
    EXPECT_TRUE(kept_->reopens().empty());
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 0U);
    EXPECT_EQ(lines_.reconfigures, 1U);
    std::vector<KeptLines::Handed> handed = kept_->take_handed();
    ASSERT_EQ(handed.size(), 1U);
    EXPECT_EQ(handed.front().index, 0U);
    ASSERT_NE(handed.front().state, nullptr);
    kept_->close();
    kept_.reset();
    EXPECT_EQ(lines_.closes, 0U);  // the next generation's now
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    EXPECT_TRUE(lines_.lines[HORN_LINE].level);
    hal_.close_channel(next_.channels.at(0), *handed.front().state);
    EXPECT_EQ(lines_.closes, 1U);
}

// The fallback (D-404): the state is closed once, nothing is written, and
// the channel is opened as a reopen; counted and logged.
TEST_F(KeptLinesTest, AFailedHandOverClosesOnceAndReopens) {
    log();
    hold();
    correspond();
    lines_.failing_reconfigure = true;
    kept_->hand_over(next_);
    std::uint64_t failures = 4;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 5U);
    EXPECT_TRUE(kept_->take_handed().empty());
    ASSERT_EQ(kept_->reopens().size(), 1U);
    EXPECT_EQ(kept_->reopens().front(), 0U);
    EXPECT_EQ(lines_.closes, 1U);
    kept_->close();
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);  // once
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-channel-handover-failed|",
                                    "CHANNEL=", "COUNT=5"}),
              1U);
}

// The same from the first half (D-404): nothing was released, and no line is
// requested by the second. The record names the call.
TEST_F(KeptLinesTest, AFailedReleaseClosesOnceAndReopens) {
    log();
    hold();
    correspond();
    lines_.failing_release_of = "c1";
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 1U);
    EXPECT_EQ(lines_.reconfigures, 0U);
    EXPECT_TRUE(kept_->take_handed().empty());
    EXPECT_TRUE(kept_->take_seeds().empty());
    ASSERT_EQ(kept_->reopens().size(), 1U);
    EXPECT_EQ(lines_.lines[LAMP_LINE].releases, 1U);  // by the close
    kept_->close();
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-channel-handover-failed|",
                                    "REASON=release_lines"}),
              1U);
}

// A first half answered REFUSED (#675): `next` asks what the unit cannot
// serve, which is no defect, so no fallback is counted or logged; the state
// is closed once, and the reopen meets the refusal and logs it there.
TEST_F(KeptLinesTest, ARefusedReleaseCountsNoFallback) {
    log();
    hold();
    correspond();
    lines_.refused_release_of = "c1";
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 0U);
    EXPECT_EQ(lines_.reconfigures, 0U);
    EXPECT_TRUE(kept_->take_handed().empty());
    ASSERT_EQ(kept_->reopens().size(), 1U);
    kept_->close();
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(count_with(logged(), {"io-channel-handover-failed"}), 0U);
}

// A channel that nothing takes over after all is ended and closed by the
// first half (D-404): each output not ended before writes its `on_shutdown`
// once, journalled, and then its lines are released.
TEST_F(KeptLinesTest, AChannelNotTakenOverIsEndedOnceByTheHandOver) {
    log();
    hold();
    kept_->hand_over(next_);  // no correspondence
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 0U);
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_LT(lines_.last_safe_call, lines_.last_close_call);
    EXPECT_TRUE(kept_->reopens().empty());
    kept_->close();
    kept_.reset();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);  // none twice
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 0U);  // hold
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-failsafe|",
                                    "OUTPUT=lamp_cmd", "TO=applied"}),
              1U);
}

// G6: safe once, whatever on_shutdown and on_generation_change say, and
// the line handed over stays at the safe level, written no more.
TEST_F(KeptLinesTest, TheLimitWritesTheSafeValueOnce) {
    hold();
    kept_->limit_passed();
    kept_->limit_passed();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_.lines[HORN_LINE].level);
    correspond();
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(kept_->take_handed().size(), 1U);
    EXPECT_EQ(lines_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_.lines[HORN_LINE].level);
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

// The same before the configuration is this object's: no state is ever
// freed without its channel closed (the C++ review of PR 601).
TEST_F(KeptLinesTest, ALineHeldBeforeTheConfigurationIsOwnedIsEndedToo) {
    hold(HIGH, false);
    kept_.reset();
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_.closes, 1U);
}

// A plan whose lines were never held ends nothing: no record says that an
// output is left uncontrolled.
TEST_F(KeptLinesTest, APlanNeverCarriedOutEndsNothing) {
    log();
    const CompiledConfig left = compiled();
    const std::array<OutputAt, 2> staying{LAMP, HORN};
    kept_->plan(left, staying);
    kept_.reset();
    EXPECT_TRUE(logged().empty());
    EXPECT_EQ(lines_.calls, 0U);
}

// The limit's write gets no known result (13.5): the level is not the one
// written before it any more. The reopen leaves the line as it is, and an
// output left with nothing in control of it reports its level unknown.
TEST_F(KeptLinesTest, AWriteOfUnknownResultLeavesNoLevel) {
    log();
    hold();
    lines_.unknown_writes = 2;
    kept_->limit_passed();
    kept_->end();
    // The horn's on_shutdown is hold.
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-output-uncontrolled|",
                                    "OUTPUT=horn_cmd", "LEVEL=unknown"}),
              1U);
}

// The same from a call that answers FAILED, as a `gpio` line's does (D-411).
TEST_F(KeptLinesTest, AFailedWriteOfUnknownResultLeavesNoLevel) {
    log();
    hold();
    lines_.unknown_writes = 2;
    lines_.unknown_fails = true;
    kept_->limit_passed();
    kept_->end();
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-output-uncontrolled|",
                                    "OUTPUT=horn_cmd", "LEVEL=unknown"}),
              1U);
}

// A write call that fails before it touches the line, and sets no result, is
// journalled failed (D-411).
TEST_F(KeptLinesTest, AFailedCallWithNoResultIsNotApplied) {
    log();
    hold();
    lines_.failing_safe = 1;
    kept_->limit_passed();
    EXPECT_TRUE(lines_.lines[LAMP_LINE].level);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, {"OUTPUT=lamp_cmd", "TO=failed"}), 1U);
    EXPECT_EQ(count_with(lines, {"OUTPUT=lamp_cmd", "TO=applied"}), 0U);
}

// The device goes away while its lines are held (D-351): the first write
// finds it, nothing more is sent to it but the close, and each line is
// opened again as a reopen requests it: at its safe value (both have one,
// off), never at the level written last.
TEST_F(KeptLinesTest, AChannelGoneWhileHeldIsNotWrittenAgain) {
    hold();
    const std::uint32_t calls = lines_.calls;
    lines_.gone.store(true);
    kept_->limit_passed();
    EXPECT_EQ(lines_.calls, calls + 1);
    correspond();
    kept_->hand_over(next_);
    // Not handed (D-404): its channel's opens are reopens, so that the
    // scan's take-over is a reopen's (the SCADA review of PR 596): named
    // once; each line at its safe value, by the reopen's own rule.
    ASSERT_EQ(kept_->reopens().size(), 1U);
    EXPECT_EQ(kept_->reopens().front(), 0U);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(lines_.reconfigures, 0U);
    EXPECT_TRUE(kept_->take_handed().empty());
    kept_->close();
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
}

// A channel held gone (D-406: a GONE the scan never took, at the join): no
// call is made on it but its close, its opens are reopens, and an output
// left with nothing in control of it reports its level unknown, not the
// one written before the device went away.
TEST_F(KeptLinesTest, AChannelHeldGoneIsOnlyClosedAndItsLevelIsUnknown) {
    log();
    hold(HIGH, true, true);
    const std::uint32_t calls = lines_.calls;
    kept_->limit_passed();
    EXPECT_EQ(lines_.calls, calls);
    kept_->end();
    // The lamp's on_shutdown is safe: not written to a gone line.
    EXPECT_EQ(lines_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_EQ(lines_.calls_after_close, 0U);
    EXPECT_EQ(count_with(logged(), {"MESSAGE_ID=io-output-uncontrolled|",
                                    "OUTPUT=horn_cmd", "LEVEL=unknown"}),
              1U);
}

// A channel that was not open has no line to hold.
TEST_F(KeptLinesTest, AChannelNeverOpenIsNotHeld) {
    const std::array<OutputAt, 1> staying{LAMP};
    auto left = std::make_unique<CompiledConfig>(compiled());
    kept_->plan(*left, staying);
    kept_->drop_not_held();
    EXPECT_TRUE(kept_->empty());
    kept_->own(std::move(left));
    kept_->hand_over(next_);
    EXPECT_EQ(next_keys(LAMP).at_start, AtStart::SAFE);  // its own
}

}  // namespace
// `seeded` is the safe value G6 wrote, as the line holds it.
void expect_safe_seed(const KeptLines::SeedAt& seeded, const TestLines& lines) {
    EXPECT_EQ(seeded.seed.shown, detail::OutputSeed::Shown::SAFE);
    EXPECT_TRUE(seeded.seed.written.has_value());
    const std::uint32_t line =
        seeded.place.output == LAMP.output ? LAMP_LINE : HORN_LINE;
    EXPECT_EQ(seeded.seed.written.value_or(RawValue{}).pattern,
              lines.lines.at(line).level ? 1U : 0U);
}

// The C++ review of PR 663 (M7): G6 wrote each output's safe value while
// the lines were held; the hand-over seeds it as that safe value, shown as
// an OK write, its level last written being that value.
TEST_F(KeptLinesTest, ALimitWriteIsSeededAsTheSafeValue) {
    hold();
    kept_->limit_passed();
    correspond();
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    const std::vector<KeptLines::SeedAt> seeds = kept_->take_seeds();
    ASSERT_EQ(seeds.size(), 2U);
    for (const KeptLines::SeedAt& seeded : seeds) {
        expect_safe_seed(seeded, lines_);
    }
    for (KeptLines::Handed& handed : kept_->take_handed()) {
        hal_.close_channel(next_.channels.at(handed.index), *handed.state);
    }
}

// M9: that write's result was not known: no level is known, so the target
// is shown BAD with NOT_INIT, never the old value.
TEST_F(KeptLinesTest, AnUnknownLimitWriteIsSeededAsNotKnown) {
    hold();
    lines_.unknown_writes = 2;
    kept_->limit_passed();
    correspond();
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    const std::vector<KeptLines::SeedAt> seeds = kept_->take_seeds();
    ASSERT_EQ(seeds.size(), 2U);
    for (const KeptLines::SeedAt& seeded : seeds) {
        EXPECT_EQ(seeded.seed.shown, detail::OutputSeed::Shown::NOT_KNOWN);
        EXPECT_FALSE(seeded.seed.written.has_value());
    }
    for (KeptLines::Handed& handed : kept_->take_handed()) {
        hal_.close_channel(next_.channels.at(handed.index), *handed.state);
    }
}

// The C++ review of PR 663: a backend that does not reconfigure yet (`iio`)
// is no defect: no `reconfigure_channel`, the state
// closed once and the channel opened as a reopen, logged at NOTICE, not
// counted as a failed hand-over.
TEST_F(KeptLinesTest, ABackendThatDoesNotReconfigureIsReopenedQuietly) {
    log();
    hold();
    correspond();
    lines_.not_reconfiguring = true;
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 0U);
    EXPECT_EQ(lines_.reconfigures, 0U);
    EXPECT_EQ(lines_.closes, 1U);
    EXPECT_TRUE(kept_->take_handed().empty());
    ASSERT_EQ(kept_->reopens().size(), 1U);
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, {"MESSAGE_ID=io-channel-reopened|"}), 1U);
    EXPECT_EQ(count_with(lines, {"MESSAGE_ID=io-channel-handover-failed|"}),
              0U);
}

// A channel that keeps its name and changes its backend, each of the two
// one that reconfigures its own channels: asked of the pair, `reconfigures`
// is false, and the channel is reopened quietly too, not a counted fallback
// (the C++ review of PR 663; the lead's ruling on 107-g3c-2).
TEST_F(KeptLinesTest, ABackendChangedUnderTheSameNameIsReopenedQuietly) {
    lines_.other_backend = &next_.channels.at(0);
    // Each version alone would answer true.
    ASSERT_TRUE(hal_.reconfigures(next_.channels.at(0), next_.channels.at(0)));
    const CompiledChannel before;
    ASSERT_TRUE(hal_.reconfigures(before, before));
    log();
    hold();
    correspond();
    kept_->hand_over(next_);
    std::uint64_t failures = 0;
    kept_->reconfigure(next_, failures);
    EXPECT_EQ(failures, 0U);
    EXPECT_EQ(lines_.reconfigures, 0U);
    EXPECT_TRUE(kept_->take_handed().empty());
    ASSERT_EQ(kept_->reopens().size(), 1U);
    kept_.reset();
    EXPECT_EQ(lines_.closes, 1U);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, {"MESSAGE_ID=io-channel-reopened|"}), 1U);
    EXPECT_EQ(count_with(lines, {"MESSAGE_ID=io-channel-handover-failed|"}),
              0U);
}

}  // namespace scada::driver
