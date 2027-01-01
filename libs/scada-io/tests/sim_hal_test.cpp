// The simulator backend on the shared state (driver interface contract 14;
// #107, D-307): the open finds the channel and its lines and takes the lock,
// the tool's settings reach the calls, and every write is reported.

#include "io_fixture.h"
#include "scada/common/log.h"
#include "scada/common/mapped_region.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/transport.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_command.h"
#include "scada/io/sim_state.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using sim::Call;
using sim::SimState;

constexpr std::uint32_t RING = 8;
constexpr std::uint32_t LEVEL = 0;   // analog input, ramp 0..10 over 1 s
constexpr std::uint32_t BUTTON = 1;  // digital input, square of 1 s
constexpr std::uint32_t LAMP = 2;    // output, `at_start: hold`
constexpr std::uint32_t HORN = 3;    // output, `at_start: safe`, safe on

// Points as hal_test.cpp's tree, with `hold` for the lamp; each line's key
// in the state is its address.
std::string tree() {
    return test::io_tree(
        "backend: simulator",
        "          - { name: level, address: { channel: level, profile: { "
        "type: ramp, max: 10, period: 1s } } }\n"
        "          - { name: button, address: { line: 1, direction: input, "
        "profile: { type: square, period: 1s } } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: hold } }\n"
        "          - { name: horn, access: rw, storage: volatile, address: "
        "{ line: 3, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.horn, no_feedback: true }\n");
}

// As `tree()`, with the lamp also `at_start: safe`, its safe state off: two
// safe outputs on one channel.
std::string two_safe_tree() {
    return test::io_tree(
        "backend: simulator",
        "          - { name: level, address: { channel: level, profile: { "
        "type: ramp, max: 10, period: 1s } } }\n"
        "          - { name: button, address: { line: 1, direction: input, "
        "profile: { type: square, period: 1s } } }\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: safe } }\n"
        "          - { name: horn, access: rw, storage: volatile, address: "
        "{ line: 3, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.horn, no_feedback: true }\n");
}

// A clock that moves on by `step_ns` at each reading, so that a delay the
// tool set ends.
class SteppingClock final : public driver::Clock {
public:
    SCADA_RT [[nodiscard]] std::int64_t monotonic_ns() const noexcept override {
        race();
        now_ns_ += step_ns_;
        return now_ns_;
    }
    SCADA_RT [[nodiscard]] std::int64_t realtime_ns() const noexcept override {
        return monotonic_ns();
    }
    void set_step(std::int64_t step_ns) noexcept { step_ns_ = step_ns; }
    [[nodiscard]] std::int64_t now() const noexcept { return now_ns_; }
    // At the next reading, `tool` sets `line` of channel 0 to refuse: the
    // tool's move between the open's check and its placement (PR 479).
    void refuse_at_next_reading(SimState& tool, std::uint32_t line) noexcept {
        racing_tool_ = &tool;
        racing_line_ = line;
    }

private:
    SCADA_RT void race() const noexcept {
        if (racing_tool_ != nullptr) {
            racing_tool_->set_write_mode(0, racing_line_,
                                         sim::WriteMode::REFUSE);
            racing_tool_ = nullptr;
        }
    }

    mutable std::int64_t now_ns_ = 1'000'000'000;
    std::int64_t step_ns_ = 0;
    mutable SimState* racing_tool_ = nullptr;
    std::uint32_t racing_line_ = 0;
};

class IoSimHal : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> made_dir =
            scada::test::TempDirectory::create("scada-io-sim-hal-");
        if (!made_dir) {
            GTEST_FAIL() << "no temporary directory";
        }
        state_path_ = (made_dir->path() / "state").string();
        temp_.emplace(std::move(*made_dir));
        const std::vector<sim::SimChannelSpec> channels{
            {.name = "c1", .lines = {"level", "1", "2", "3"}},
            {.name = "other", .lines = {"0"}},
        };
        Result<SimState> made = SimState::create(state_path_, channels, RING);
        ASSERT_TRUE(made.ok()) << made.status().message();
        tool_ = std::move(made).value();
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the test's one thread
        ASSERT_EQ(::setenv(IoHal::SIM_STATE_VARIABLE, state_path_.c_str(), 1),
                  0);
        compiled_ = test::compile_io(tree());
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
        hal_ = std::make_unique<IoHal>(clock_);
    }

    void TearDown() override {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the test's one thread
        ::unsetenv(IoHal::SIM_STATE_VARIABLE);
    }

    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled_.config.channels.at(0);
    }

    // The channel's one device, disabled in the configuration.
    void disable_the_device() {
        compiled_.config.channels.at(0).devices.at(0).enabled = false;
    }

    // The stop step's `at_start` for output `output`: not requested.
    void leave_out(std::size_t output) {
        compiled_.config.channels.at(0)
            .devices.at(0)
            .outputs.at(output)
            .fail_safe.at_start = driver::AtStart::NOT_REQUESTED;
    }

    [[nodiscard]] HalStatus open(
        driver::OpenKind kind = driver::OpenKind::START) {
        return hal_->open_channel(channel(), kind, state_);
    }

    // The samples of one read by point; -1 for a point not read.
    [[nodiscard]] std::array<double, 4> read(
        HalStatus expected = HalStatus::OK) {
        std::array<driver::DeliveredSample, 8> storage{};
        driver::SampleSink sink(storage);
        EXPECT_EQ(hal_->read_inputs(channel(), *state_, sink), expected);
        std::array<double, 4> values{-1, -1, -1, -1};
        for (const driver::DeliveredSample& sample : sink.samples()) {
            const driver::RawValue& raw = sample.sample.raw;
            values.at(sample.point) = raw.kind == driver::RawKind::BOOL
                                          ? static_cast<double>(raw.number_u)
                                          : raw.number_f;
        }
        return values;
    }

    // One write of `value` to `point` by `call`; its result, or nothing if
    // the call failed.
    [[nodiscard]] std::optional<HalWriteResult> write(std::uint32_t point,
                                                      bool value,
                                                      Call call = Call::WRITE) {
        const std::array<HalWrite, 1> writes{
            HalWrite{.point = point, .value = driver::raw_bool(value)}};
        std::array<HalWriteResult, 1> results{};
        const HalStatus status =
            call == Call::SAFE
                ? hal_->set_safe_state(channel(), *state_, writes, results)
                : hal_->write_outputs(channel(), *state_, writes, results);
        if (status != HalStatus::OK) {
            return std::nullopt;
        }
        return results[0];
    }

    // The channel of `text` in place of `tree()`'s.
    void use_tree(const std::string& text) {
        compiled_ = test::compile_io(text);
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
    }

    // A HAL whose records go to `sink`, in place of the first.
    void use_logger(std::unique_ptr<LogSink> sink) {
        Result<Logger> made = Logger::create(
            std::move(sink), LoggerOptions{.component = "scada-io-test",
                                           .min_level = LogLevel::DEBUG});
        ASSERT_TRUE(made.ok());
        logger_.emplace(std::move(made).value());
        hal_ = std::make_unique<IoHal>(clock_, &*logger_);
    }

    // Ends the HAL and its logger, so that every record has reached the
    // sink.
    void end_logger() {
        state_.reset();
        hal_.reset();
        logger_.reset();
    }

    // A HAL that reports its writes as `writer`'s, in place of the first.
    void use_writer(sim::SimWriter writer) {
        hal_ = std::make_unique<IoHal>(clock_, nullptr, writer);
    }

    [[nodiscard]] const IoHal& hal() const { return *hal_; }
    [[nodiscard]] SimState& tool() { return tool_; }
    [[nodiscard]] SteppingClock& clock() { return clock_; }
    [[nodiscard]] const std::string& state_path() const { return state_path_; }
    [[nodiscard]] std::unique_ptr<HalChannelState>& state() { return state_; }

private:
    std::optional<scada::test::TempDirectory> temp_;
    std::string state_path_;
    SimState tool_;
    test::IoCompiled compiled_;
    SteppingClock clock_;
    std::optional<Logger> logger_;
    std::unique_ptr<IoHal> hal_;
    std::unique_ptr<HalChannelState> state_;
};

// Each record a logger delivered, as "message|KEY=value|...".
class LinesSink final : public LogSink {
public:
    explicit LinesSink(std::vector<std::string>& lines) : lines_(&lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        try {
            std::string line(record.message);
            for (const LogField& field : record.fields) {
                line.append("|").append(field.key).append("=").append(
                    field.value);
            }
            lines_->push_back(std::move(line));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    std::vector<std::string>* lines_;
};

// The C++ review of PR 655: a REPLACE output is placed by its `at_start` in
// the shared state too, as a START open places it. The lamp, held (no level
// in the shared state), becomes `active_low` with `at_start: safe`.
TEST_F(IoSimHal, AReplacedOutputIsPlacedInTheSharedState) {
    ASSERT_EQ(open(), HalStatus::OK);
    ASSERT_EQ(tool().levels(0).at(LAMP).level, std::nullopt);
    std::string text = tree();
    constexpr std::string_view HELD =
        "line: 2, direction: output, at_start: hold";
    text.replace(
        text.find(HELD), HELD.size(),
        "line: 2, direction: output, at_start: safe, active_low: true");
    const test::IoCompiled next = test::compile_io(text);
    ASSERT_TRUE(next.status.ok()) << next.errors;
    const driver::CompiledChannel& after = next.config.channels.at(0);
    std::array<driver::LineChange, 4> changes{};
    hal().classify_change(channel(), after, changes);
    ASSERT_EQ(changes.at(LAMP).kind, driver::LineChangeKind::REPLACE);
    ASSERT_EQ(hal().release_lines(channel(), after, changes, *state()),
              HalStatus::OK);
    EXPECT_EQ(tool().levels(0).at(LAMP).level, std::nullopt);  // not yet
    ASSERT_EQ(hal().reconfigure_channel(channel(), after, changes, *state()),
              HalStatus::OK);
    const std::vector<sim::SimLevel> levels = tool().levels(0);
    ASSERT_EQ(levels.size(), 4U);
    EXPECT_TRUE(levels[LAMP].level.has_value());  // placed, safe
    EXPECT_EQ(levels[HORN].level, true);          // kept as it was
    hal().close_channel(after, *state());
}

TEST_F(IoSimHal, TheOpenPlacesTheSafeLevelsAsReportedSafeWrites) {
    ASSERT_EQ(open(), HalStatus::OK);
    const std::vector<sim::SimLevel> levels = tool().levels(0);
    ASSERT_EQ(levels.size(), 4U);
    EXPECT_EQ(levels[LEVEL].level, std::nullopt);
    EXPECT_EQ(levels[LAMP].level, std::nullopt);  // hold: nothing drove it
    EXPECT_EQ(levels[HORN].level, true);          // safe state on
    const sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 1U);
    EXPECT_TRUE(report.writes[0].complete);
    EXPECT_EQ(report.writes[0].line, HORN);
    EXPECT_EQ(report.writes[0].call, Call::SAFE);
    EXPECT_TRUE(report.writes[0].value);
}

// The level found on a held line is the shared state's, and low where
// nothing wrote it; a line placed by the open has none (D-411).
TEST_F(IoSimHal, TheLevelFoundOnAHeldLineIsTheSharedStates) {
    using driver::LineLevel;
    const auto found = [this] {
        std::vector<LineLevel> levels(4, LineLevel::NOT_KNOWN);
        hal().found_levels(channel(), *state(), levels);
        return levels;
    };
    ASSERT_EQ(open(), HalStatus::OK);
    std::vector<LineLevel> expected(4, LineLevel::NOT_KNOWN);
    expected[LAMP] = LineLevel::LOW;
    EXPECT_EQ(found(), expected);
    ASSERT_EQ(write(LAMP, true), HalWriteResult::OK);
    hal().close_channel(channel(), *state());
    state().reset();
    ASSERT_EQ(open(), HalStatus::OK);
    expected[LAMP] = LineLevel::HIGH;
    EXPECT_EQ(found(), expected);
}

// The stop step's NOT_REQUESTED: the line is not looked for, and a write
// that names it is refused (13.4; D-411).
TEST_F(IoSimHal, AnOutputNotRequestedIsLeftOut) {
    leave_out(1);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_TRUE(tool().report(0).writes.empty());  // no safe level placed
    EXPECT_EQ(write(HORN, true, Call::SAFE), HalWriteResult::REFUSED);
    EXPECT_EQ(write(LAMP, true, Call::SAFE), HalWriteResult::OK);
}

// DI 3.5: nothing is sent to a disabled device. The open places no safe
// level on its lines, not even one the tool refuses, and does not look for
// them; a read has no sample of it; a write to it is refused.
// A reopen after the device went away (DI 13.5; the committee on #525,
// D-351): every output with a safe value is placed at it, the lamp whose
// `at_start` is hold included, each a reported SAFE write.
TEST_F(IoSimHal, AReopenPlacesEveryOutputWithASafeValueAtIt) {
    ASSERT_EQ(open(driver::OpenKind::REOPEN), HalStatus::OK);
    const std::vector<sim::SimLevel> levels = tool().levels(0);
    ASSERT_EQ(levels.size(), 4U);
    EXPECT_EQ(levels[LEVEL].level, std::nullopt);
    EXPECT_EQ(levels[LAMP].level, true);  // hold at START; safe state on
    EXPECT_EQ(levels[HORN].level, true);
}

TEST_F(IoSimHal, ADisabledDevicesLinesAreLeftAlone) {
    disable_the_device();
    tool().set_write_mode(0, HORN, sim::WriteMode::REFUSE);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_TRUE(tool().report(0).writes.empty());
    const std::vector<sim::SimLevel> levels = tool().levels(0);
    ASSERT_EQ(levels.size(), 4U);
    EXPECT_EQ(levels[HORN].level, std::nullopt);  // at_start safe: not driven
    EXPECT_EQ(read(), (std::array<double, 4>{-1, -1, -1, -1}));
    EXPECT_EQ(write(LAMP, true), HalWriteResult::REFUSED);
    EXPECT_TRUE(tool().report(0).writes.empty());
}

TEST_F(IoSimHal, AnInputTheToolSetReplacesItsProfileUntilCleared) {
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(read()[BUTTON], 1);  // the square's first half
    tool().set_input(0, BUTTON, 0.0);
    tool().set_input(0, LEVEL, 7.5);
    std::array<double, 4> values = read();
    EXPECT_EQ(values[BUTTON], 0);
    EXPECT_EQ(values[LEVEL], 7.5);
    EXPECT_EQ(values[LAMP], -1);  // an output gives no sample
    tool().set_input(0, LEVEL, std::nullopt);
    values = read();
    EXPECT_EQ(values[LEVEL], 0);  // the ramp again, at its start
}

// B.3: a point without `profile` is `constant` 0, at every reading, and an
// output takes none; the channel opens (#564, D-361).
TEST_F(IoSimHal, PointsWithoutAProfileReadConstantZero) {
    use_tree(test::io_tree(
        "backend: simulator",
        "          - { name: level, address: { channel: level } }\n"
        "          - { name: button, address: { line: 1, direction: input } "
        "}\n"
        "          - { name: lamp, access: rw, storage: volatile, address: { "
        "line: 2, direction: output, at_start: hold } }\n"
        "          - { name: horn, access: rw, storage: volatile, address: "
        "{ line: 3, direction: output, at_start: safe } }\n",
        "  - { name: lamp_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.lamp, no_feedback: true }\n"
        "  - { name: horn_cmd, area: a, safe_state: on, kind: single, "
        "target: d1.horn, no_feedback: true }\n"));
    ASSERT_EQ(open(), HalStatus::OK);
    for (int reading = 0; reading < 3; ++reading) {
        const std::array<double, 4> values = read();
        EXPECT_EQ(values[LEVEL], 0) << reading;
        EXPECT_EQ(values[BUTTON], 0) << reading;
        EXPECT_EQ(values[LAMP], -1);  // an output gives no sample
    }
}

TEST_F(IoSimHal, EveryWriteIsReportedWithItsCallAndTime) {
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(write(LAMP, true), HalWriteResult::OK);
    const std::int64_t written_at = clock().now();
    EXPECT_EQ(write(LAMP, false, Call::SAFE), HalWriteResult::OK);
    EXPECT_EQ(write(BUTTON, true), HalWriteResult::REFUSED);  // an input

    const sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 3U);  // the horn's at the open first
    EXPECT_EQ(report.writes[1].line, LAMP);
    EXPECT_EQ(report.writes[1].call, Call::WRITE);
    EXPECT_TRUE(report.writes[1].value);
    EXPECT_EQ(report.writes[1].time_ns, written_at);
    EXPECT_EQ(report.writes[2].call, Call::SAFE);
    EXPECT_FALSE(report.writes[2].value);
    EXPECT_EQ(tool().levels(0)[LAMP].level, false);
    // The other channel's lines are untouched.
    EXPECT_EQ(tool().levels(1)[0].level, std::nullopt);
}

// One attempt of `scada-io` as the report has it.
void expect_attempt(const sim::SimWrite& attempt, std::uint32_t line, Call call,
                    bool applied) {
    SCOPED_TRACE(line);
    EXPECT_TRUE(attempt.complete);
    EXPECT_EQ(attempt.line, line);
    EXPECT_EQ(attempt.call, call);
    EXPECT_EQ(attempt.applied, applied);
    EXPECT_EQ(attempt.writer, sim::SimWriter::IO);
}

TEST_F(IoSimHal, ALineTheToolRefusesAnswersRefusedAndReportsTheAttempt) {
    ASSERT_EQ(open(), HalStatus::OK);
    tool().set_write_mode(0, LAMP, sim::WriteMode::REFUSE);
    EXPECT_EQ(write(LAMP, true), HalWriteResult::REFUSED);
    EXPECT_EQ(write(LAMP, false, Call::SAFE), HalWriteResult::REFUSED);
    EXPECT_EQ(tool().levels(0)[LAMP].level, std::nullopt);
    tool().set_write_mode(0, LAMP, sim::WriteMode::APPLY);
    EXPECT_EQ(write(LAMP, true), HalWriteResult::OK);
    EXPECT_EQ(tool().levels(0)[LAMP].level, true);

    // The horn's at the open, then the three attempts, each with its
    // result.
    const sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 4U);
    expect_attempt(report.writes[0], HORN, Call::SAFE, true);
    expect_attempt(report.writes[1], LAMP, Call::WRITE, false);
    expect_attempt(report.writes[2], LAMP, Call::SAFE, false);
    expect_attempt(report.writes[3], LAMP, Call::WRITE, true);
}

TEST_F(IoSimHal, EachAttemptNamesTheWriterTheHalWasGiven) {
    use_writer(sim::SimWriter::SAFE);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(write(LAMP, false, Call::SAFE), HalWriteResult::OK);
    const sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 2U);  // the horn's at the open, the lamp
    EXPECT_EQ(report.writes[0].writer, sim::SimWriter::SAFE);
    EXPECT_EQ(report.writes[1].writer, sim::SimWriter::SAFE);
}

// DI 13.5: a `safe` output is requested at its safe level, so a refused
// level is an open not made. Nothing is stored on any line, the attempt is
// reported, and an open once the tool applies the line again succeeds.
TEST_F(IoSimHal, ARefusedSafeLevelAtTheOpenFailsTheOpen) {
    tool().set_write_mode(0, HORN, sim::WriteMode::REFUSE);
    EXPECT_EQ(open(), HalStatus::FAILED);
    EXPECT_EQ(state(), nullptr);
    EXPECT_EQ(tool().levels(0)[HORN].level, std::nullopt);
    sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 1U);
    EXPECT_EQ(report.writes[0].line, HORN);
    EXPECT_EQ(report.writes[0].call, Call::SAFE);
    EXPECT_TRUE(report.writes[0].value);
    EXPECT_FALSE(report.writes[0].applied);

    tool().set_write_mode(0, HORN, sim::WriteMode::APPLY);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(tool().levels(0)[HORN].level, true);
    report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 2U);
    EXPECT_TRUE(report.writes[1].applied);
}

// All or none, as a real line request: the lamp's line applies, the horn's
// refuses, and neither level is stored; the retry stores both.
TEST_F(IoSimHal, ARefusedSafeLevelStoresNoOtherLineAtTheOpen) {
    use_tree(two_safe_tree());
    tool().set_write_mode(0, HORN, sim::WriteMode::REFUSE);
    EXPECT_EQ(open(), HalStatus::FAILED);
    EXPECT_EQ(tool().levels(0)[LAMP].level, std::nullopt);
    EXPECT_EQ(tool().levels(0)[HORN].level, std::nullopt);
    sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 1U);  // the horn's, refused
    expect_attempt(report.writes[0], HORN, Call::SAFE, false);

    tool().set_write_mode(0, HORN, sim::WriteMode::APPLY);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(tool().levels(0)[LAMP].level, false);
    EXPECT_EQ(tool().levels(0)[HORN].level, true);
    report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 3U);
    expect_attempt(report.writes[1], LAMP, Call::SAFE, true);
    expect_attempt(report.writes[2], HORN, Call::SAFE, true);
}

// The tool sets the horn's line to refuse after the open's check found it
// applying, as the open places it: the placement's own result fails the
// open, so a safe level refused is never answered OK (the lead's note on
// PR 479). The retry, the line applying again, places it.
TEST_F(IoSimHal, ALineRefusedWhileTheOpenPlacesItFailsTheOpen) {
    clock().refuse_at_next_reading(tool(), HORN);
    EXPECT_EQ(open(), HalStatus::FAILED);
    EXPECT_EQ(state(), nullptr);
    EXPECT_EQ(tool().levels(0)[HORN].level, std::nullopt);
    sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 1U);
    expect_attempt(report.writes[0], HORN, Call::SAFE, false);

    tool().set_write_mode(0, HORN, sim::WriteMode::APPLY);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(tool().levels(0)[HORN].level, true);
}

// With two safe lines, the race at the first: it is refused, the open
// fails, and the second is not placed or attempted.
TEST_F(IoSimHal, NoLineIsPlacedAfterOneRefusedWhileTheOpenPlacesIt) {
    use_tree(two_safe_tree());
    clock().refuse_at_next_reading(tool(), LAMP);
    EXPECT_EQ(open(), HalStatus::FAILED);
    EXPECT_EQ(state(), nullptr);
    EXPECT_EQ(tool().levels(0)[LAMP].level, std::nullopt);
    EXPECT_EQ(tool().levels(0)[HORN].level, std::nullopt);
    const sim::SimReportCopy report = tool().report(0);
    ASSERT_EQ(report.writes.size(), 1U);
    expect_attempt(report.writes[0], LAMP, Call::SAFE, false);
}

// `hold` writes nothing at the open, so a line that refuses does not stop
// it.
TEST_F(IoSimHal, ARefusingLineHeldAtTheOpenDoesNotFailIt) {
    tool().set_write_mode(0, LAMP, sim::WriteMode::REFUSE);
    ASSERT_EQ(open(), HalStatus::OK);
    EXPECT_EQ(tool().report(0).writes.size(), 1U);  // the horn's only
}

TEST_F(IoSimHal, EveryCallFailsWhileTheToolSaysSo) {
    ASSERT_EQ(open(), HalStatus::OK);
    tool().set_calls_failed(0, true);
    (void)read(HalStatus::FAILED);
    EXPECT_EQ(write(LAMP, true), std::nullopt);
    EXPECT_EQ(write(LAMP, true, Call::SAFE), std::nullopt);
    EXPECT_EQ(tool().levels(0)[LAMP].level, std::nullopt);
    tool().set_calls_failed(0, false);
    (void)read();
    EXPECT_EQ(write(LAMP, true), HalWriteResult::OK);
}

// A failed call drops a pending change of a debounced input (D-350, the
// committee's Q4): the next good sample is taken at once. The clock moves
// on 5 ms at each read.
TEST_F(IoSimHal, AFailedCallStartsTheDecodeDebounceAgain) {
    std::string debounced = tree();
    const std::string button = "line: 1, direction: input, ";
    ASSERT_NE(debounced.find(button), std::string::npos);
    debounced.insert(debounced.find(button) + button.size(),
                     "debounce: 30ms, ");
    use_tree(debounced);
    ASSERT_EQ(open(), HalStatus::OK);
    clock().set_step(5'000'000);
    tool().set_input(0, BUTTON, 0.0);
    EXPECT_EQ(read()[BUTTON], 0);  // the first sample, at once
    tool().set_input(0, BUTTON, 1.0);
    EXPECT_EQ(read()[BUTTON], 0);  // pending for 30 ms
    tool().set_calls_failed(0, true);
    (void)read(HalStatus::FAILED);
    tool().set_calls_failed(0, false);
    EXPECT_EQ(read()[BUTTON], 1);  // at once, 5 ms later
}

TEST_F(IoSimHal, ACallTakesTheDelayTheToolSet) {
    ASSERT_EQ(open(), HalStatus::OK);
    constexpr std::uint32_t DELAY_MS = 30;
    tool().set_delay(0, Call::WRITE, DELAY_MS);
    clock().set_step(1'000'000);  // 1 ms per reading of the clock
    const std::int64_t before = clock().now();
    EXPECT_EQ(write(LAMP, true), HalWriteResult::OK);
    EXPECT_GE(clock().now() - before, std::int64_t{DELAY_MS} * 1'000'000);
    // A read has no delay of its own.
    const std::int64_t read_from = clock().now();
    (void)read();
    EXPECT_LT(clock().now() - read_from, std::int64_t{DELAY_MS} * 1'000'000);
}

TEST_F(IoSimHal, TheOpenAnswersAsTheToolSetIt) {
    tool().set_open_fault(0, sim::OpenFault::ABSENT);
    EXPECT_EQ(open(), HalStatus::ABSENT);
    tool().set_open_fault(0, sim::OpenFault::FAILED);
    EXPECT_EQ(open(), HalStatus::FAILED);
    tool().set_open_fault(0, sim::OpenFault::REFUSED);  // #675
    EXPECT_EQ(open(), HalStatus::REFUSED);
    tool().set_open_fault(0, sim::OpenFault::NONE);
    EXPECT_EQ(open(), HalStatus::OK);
}

TEST_F(IoSimHal, AnOpenWithoutItsChannelOrLinesFails) {
    std::filesystem::remove(state_path());
    const std::vector<sim::SimChannelSpec> channels{
        {.name = "c1", .lines = {"level", "1", "2"}},  // no line 3
    };
    ASSERT_TRUE(SimState::create(state_path(), channels, RING).ok());
    EXPECT_EQ(open(), HalStatus::REFUSED);
    EXPECT_EQ(state(), nullptr);
}

// The refusal's record has its MESSAGE_ID (DI 11.3), the channel and the
// reason.
TEST_F(IoSimHal, ARefusedOpenIsRecordedWithItsMessageId) {
    std::vector<std::string> lines;
    use_logger(std::make_unique<LinesSink>(lines));
    std::filesystem::remove(state_path());
    const std::vector<sim::SimChannelSpec> channels{
        {.name = "other", .lines = {"0"}},
    };
    ASSERT_TRUE(SimState::create(state_path(), channels, RING).ok());
    EXPECT_EQ(open(), HalStatus::REFUSED);
    end_logger();
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0],
              "simulator state: channel not opened"
              "|MESSAGE_ID=io-sim-channel-not-opened|CHANNEL=c1"
              "|REASON=no channel of this name");
}

// A disabled device's lines need not exist (DI 3.5): they are not requested.
TEST_F(IoSimHal, AnOpenWithoutTheLinesOfADisabledDeviceSucceeds) {
    std::filesystem::remove(state_path());
    const std::vector<sim::SimChannelSpec> channels{
        {.name = "c1", .lines = {"level", "1", "2"}},  // no line 3
    };
    ASSERT_TRUE(SimState::create(state_path(), channels, RING).ok());
    disable_the_device();
    EXPECT_EQ(open(), HalStatus::OK);
}

TEST_F(IoSimHal, AnOpenWithoutAStateFileFails) {
    std::filesystem::remove(state_path());
    EXPECT_EQ(open(), HalStatus::FAILED);
}

TEST_F(IoSimHal, AnOpenFailsWhileAnotherHoldsTheLock) {
    // As a second `scada-io` on the same state would find it.
    ASSERT_EQ(tool().lock().code(), StatusCode::OK);
    EXPECT_EQ(open(), HalStatus::FAILED);
}

TEST_F(IoSimHal, TheHalHoldsTheLockFromItsFirstOpen) {
    ASSERT_EQ(open(), HalStatus::OK);
    // As the stop step would find it while `scada-io` runs.
    Result<SimState> stop_step =
        SimState::open(state_path(), MapAccess::READ_WRITE);
    ASSERT_TRUE(stop_step.ok());
    EXPECT_EQ(stop_step.value().lock().code(), StatusCode::UNAVAILABLE);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
