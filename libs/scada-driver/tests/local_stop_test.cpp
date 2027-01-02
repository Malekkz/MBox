// The orderly stop of local outputs (driver interface contract 13.4, 13.5;
// #287 slice 287-d1, D-254), on the test HAL with a clock the test moves:
// on_shutdown at the stop, no order after it, the bound, a channel never
// opened, a late open, the write budgets, and the close after the writes.
// Conformance test 38's framework rows for the orderly stop.

#include "local_stop.h"
#include "channel_end.h"
#include "channel_opener.h"
#include "channel_thread.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "fail_safe_budget.h"
#include "hal_fixture.h"
#include "kept_lines.h"
#include "log_limit.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/reload.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "sim_transport.h"
#include "tag_writer.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::ChannelOpener;
using detail::FailSafeEvent;
using detail::FailSafeRecord;
using detail::FailSafeState;
using detail::LocalStop;
using detail::LocalStopReport;
using detail::Order;
using detail::OrderLink;
using detail::ScanChannel;
using detail::ScanEngine;
using test::compile_with;
using test::ControlHost;
using test::HalCompiled;
using test::RecordingTags;
using test::StepClock;
using test::TestHal;
using test::TestLines;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::int64_t SECOND_NS = 1'000'000'000;
constexpr std::uint32_t LAMP = 1;  // d1's points
constexpr std::uint32_t HORN = 2;
constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::uint32_t HORN_LINE = 6;
constexpr std::size_t CAPACITY = 8;
constexpr std::chrono::seconds WAIT{30};

// The lamp's on_shutdown is safe (off), the horn's hold; neither acts on
// control lost, so only the stop writes.
std::string tree(std::string_view lamp_keys = "") {
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, " +
               std::string(lamp_keys) +
               "address: { line: 5, direction: output, at_start: hold } }\n"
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

// An order ended by the stop: ABORTED NOT_STARTED, nothing sent (A-2).
bool aborted(const detail::Outcome& outcome) {
    return outcome.status == SCADA_RESULT_ABORTED &&
           outcome.reason == static_cast<std::uint16_t>(Reason::NOT_STARTED) &&
           !outcome.sent;
}

// Whether `done` holds within WAIT.
template <typename Done>
[[nodiscard]] bool eventually(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + WAIT;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// What a scan thread is given for tree()'s one channel, without a tag file:
// its context of none refuses every handle.
std::vector<detail::ScanBegin> one_channel_begin() {
    constexpr std::size_t POINTS = 3;
    constexpr std::size_t OUTPUTS = 2;
    std::vector<detail::ScanBegin> begins(1);
    detail::PointHandles& points = begins.front().points;
    points.first = {0};
    points.handles.assign(POINTS, 1);
    points.bit_first.assign(POINTS, 0);
    points.panels.assign(OUTPUTS, SCADA_INVALID_HANDLE);
    points.panel_first = {0};
    points.fail_safes.assign(OUTPUTS, SCADA_INVALID_HANDLE);
    begins.front().watch.first = {0};
    begins.front().watch.outputs.resize(OUTPUTS);
    return begins;
}

// An end of every output, and an end of none.
const detail::ChannelEnd EVERY{.every = true, .gone = {}, .handovers = {}};
const detail::ChannelEnd NONE{};

class LocalStopTest : public ::testing::Test {
protected:
    void SetUp() override { set_up(""); }

    void set_up(std::string_view lamp_keys) {
        HalCompiled compiled = compile_with(hal_, tree(lamp_keys));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get()).ok());
        Result<Logger> made = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(16);
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
        opener_ =
            std::make_unique<ChannelOpener>(hal_, config_.channels, clock_);
    }

    void build(detail::FailSafeBudgets* budgets = nullptr) {
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &opener_->slot(0),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(
            hal_, channels, clock_,
            detail::FailSafeSettings{.grace_ns = 0, .budgets = budgets});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
        stop_ = std::make_unique<LocalStop>(*engine_, *opener_, clock_);
        stop_->set_log(queue_);
    }

    // Opens the channel and lets the scan thread take it over, with both
    // output lines found high.
    void open_and_run() {
        lines_hal_.lines[LAMP_LINE].level = true;
        lines_hal_.lines[HORN_LINE].level = true;
        ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
        engine_->scan();
        ASSERT_TRUE(opener_->slot(0).adopted());
    }

    [[nodiscard]] Order order_of(std::uint32_t point, std::uint32_t output) {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = point;
        made.output = output;
        made.list = OrderList::ON;
        // The epoch check 8 read: the one the scan published last.
        made.epoch = link_.device(0).epoch();
        made.request.source = SCADA_SOURCE_OPERATOR;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10 * SECOND_NS;
        made.value.written = bool_value(true);
        return made;
    }

    [[nodiscard]] std::vector<detail::Outcome> outcomes() {
        std::vector<detail::Outcome> taken;
        detail::Outcome outcome{};
        while (link_.take_outcome(outcome)) {
            taken.push_back(outcome);
        }
        return taken;
    }

    // The one outcome posted since the last read; none if not exactly one.
    [[nodiscard]] std::optional<detail::Outcome> one_outcome() {
        const std::vector<detail::Outcome> taken = outcomes();
        if (taken.size() != 1) {
            return std::nullopt;
        }
        return taken.front();
    }

    // The command thread's eventfd was raised since it was last read.
    bool woke() {
        std::uint64_t count = 0;
        return ::read(wake_.get(), &count, sizeof(count)) ==
               static_cast<ssize_t>(sizeof(count));
    }

    std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    // An end of no output run until it settled: what a reload's end leaves
    // behind when a stop gives it up (d2d-2).
    void ended_with_cycles(detail::EndFailureLimit& failures) {
        // The stop keeps a pointer to its end: one that outlives it.
        static const detail::ChannelEnd NOTHING{};
        stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, NOTHING,
                         failures);
        constexpr int END_CYCLES = 3;
        for (int cycle = 0; cycle < END_CYCLES; ++cycle) {
            engine_->scan();
        }
        ASSERT_TRUE(stop_->step(clock_.monotonic_ns()));  // nothing to wait for
    }

    // A fresh engine on a fresh opener, its channel open and its device
    // demoted, so that only a write that ignores the device goes out.
    void new_engine_demoted() {
        stop_.reset();
        if (opener_ != nullptr) {
            (void)opener_->close_all();
        }
        engine_.reset();
        opener_ =
            std::make_unique<ChannelOpener>(hal_, config_.channels, clock_);
        build();
        open_and_run();
        lines_hal_.failing_reads = 1000;
        engine_->scan();
        ASSERT_EQ(link_.device(0).state(), DeviceStatus::DEMOTED);
    }

    // What one cycle answered for an end posted while it ran: whether
    // `stop_done` held for the end, and whether the lamp was written.
    struct RaceResult {
        bool answered = false;
        bool written = false;
    };
    // After an end of nothing is taken, one scan cycle runs on its own
    // thread while this thread, after `delay` yields, posts an end of every
    // output and then the generation limit (C++ on PR 703, D-419).
    RaceResult race_end_and_limit(int delay) {
        const std::uint64_t first = engine_->request_channel_end(NONE);
        engine_->scan();
        EXPECT_TRUE(engine_->stop_done(first));
        const std::uint32_t before = lines_hal_.lines[LAMP_LINE].safe_writes;
        std::atomic<bool> start{false};
        std::thread cycle([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            engine_->scan();
        });
        start.store(true, std::memory_order_release);
        for (int wait = 0; wait < delay; ++wait) {
            std::this_thread::yield();
        }
        const std::uint64_t end = engine_->request_channel_end(EVERY);
        (void)engine_->request_generation_limit();
        cycle.join();
        return RaceResult{
            .answered = engine_->stop_done(end),
            .written = lines_hal_.lines[LAMP_LINE].safe_writes > before};
    }
    // One cycle, with `post` run inside it: after the cycle took its
    // requests, before it publishes (#702).
    void cycle_posting(const std::function<void()>& post) {
        bool posted = false;
        lines_hal_.before_read = [&] {
            if (!std::exchange(posted, true)) {
                post();
            }
        };
        engine_->scan();
        lines_hal_.before_read = nullptr;
        ASSERT_TRUE(posted);
    }
    // A second stop on the engine, begun from inside the next cycle.
    void begin_inside_the_next_cycle(LocalStop& stop) {
        cycle_posting(
            [&] { stop.begin(clock_.monotonic_ns(), 10 * SECOND_NS); });
    }
    // `stop` finished, its journal records kept.
    static LocalStopReport finish_keeping(
        LocalStop& stop, std::vector<FailSafeRecord>& records) {
        return stop.finish([&records](const FailSafeRecord& record) {
            records.push_back(record);
        });
    }
    // The stop to its end: step() at `now` until done, then finish().
    LocalStopReport run_stop(std::vector<FailSafeRecord>* records = nullptr) {
        for (int cycle = 0; cycle < 100; ++cycle) {
            engine_->scan();
            if (stop_->step(clock_.monotonic_ns())) {
                break;
            }
            clock_.advance(SECOND_NS / 10);
        }
        return stop_->finish([records](const FailSafeRecord& record) {
            if (records != nullptr) {
                records->push_back(record);
            }
        });
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive, named as in the other scan fixtures
    TestLines lines_hal_;
    TestHal hal_{lines_hal_};
    CompiledConfig config_;
    StepClock clock_;
    RecordingTags tags_;
    ControlHost host_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 1};
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    std::unique_ptr<ChannelOpener> opener_;
    std::unique_ptr<ScanEngine> engine_;
    std::unique_ptr<LocalStop> stop_;
    std::uint64_t tickets_ = 0;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// --- on_shutdown (13.4; test 38) -------------------------------------------

TEST_F(LocalStopTest, TheStopWritesSafeLeavesHoldThenClosesTheLines) {
    build();
    open_and_run();
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    const LocalStopReport report = run_stop();
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);  // safe: off
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);  // hold: untouched
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);
    EXPECT_FALSE(report.timed_out);
    EXPECT_EQ(report.not_applied, 0U);
    EXPECT_EQ(report.failed, 0U);
    EXPECT_EQ(report.unadopted, 0U);
    // close_channel after set_safe_state (13.5): the lines are released,
    // and no write reached the state once it was closed.
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_GT(lines_hal_.last_safe_call, 0U);
    EXPECT_LT(lines_hal_.last_safe_call, lines_hal_.last_close_call);
    EXPECT_EQ(lines_hal_.calls_after_close, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].requested);
    EXPECT_GT(report.journalled, 0U);
}

// --- A channel that ends while the process goes on (Q4 of 107-c2b; D-353) ---

// One attempt although the last call failed, which D-253 would hold back:
// the line is released right after it. An OK is the end state.
TEST_F(LocalStopTest, AnEndWritesOnceEvenAfterAFailedCall) {
    build();
    open_and_run();
    // Every read from here on, so that the device never returns.
    lines_hal_.failing_reads = 1000;
    engine_->scan();
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::DEMOTED);
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, EVERY, failures);
    const LocalStopReport report = run_stop();
    EXPECT_FALSE(report.timed_out);
    EXPECT_EQ(report.failed + report.not_applied, 0U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);  // hold
}

// A refused end write is not tried again: FAILED, a NOT_APPLIED record in
// the journal, one ERROR record, and the lines are released all the same.
TEST_F(LocalStopTest, AFailedEndWriteIsNotRepeatedAndIsLogged) {
    build();
    open_and_run();
    lines_hal_.refusing_writes = 5;
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, EVERY, failures);
    for (int cycle = 0; cycle < 3; ++cycle) {
        engine_->scan();
        clock_.advance(100 * SECOND_NS);
    }
    std::vector<FailSafeRecord> records;
    const LocalStopReport report = run_stop(&records);
    EXPECT_EQ(lines_hal_.refusing_writes, 4U);  // one attempt
    EXPECT_EQ(report.failed, 1U);
    EXPECT_EQ(std::ranges::count(records, detail::FailSafeEvent::NOT_APPLIED,
                                 &FailSafeRecord::event),
              1);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(count_with(logged(), "io-failsafe-end-failed"), 1U);
}

// Only the rows named end: another keeps its line as it is, and the end does
// not wait for it. Every order is ended, as at the stop.
TEST_F(LocalStopTest, ARowNotNamedIsNotWritten) {
    build();
    open_and_run();
    Order lamp_on = order_of(LAMP, 0);
    ASSERT_TRUE(link_.admit(lamp_on));
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, NONE, failures);
    engine_->scan();
    EXPECT_TRUE(stop_->step(clock_.monotonic_ns()));
    const std::optional<detail::Outcome> outcome = one_outcome();
    ASSERT_TRUE(outcome.has_value());
    EXPECT_TRUE(aborted(outcome.value_or(detail::Outcome{})));
    const LocalStopReport report = stop_->finish({});
    EXPECT_EQ(report.failed + report.not_applied, 0U);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
}

// A row not named whose own condition is PENDING, held back because its
// device is not usable (D-253), does not hold up the end: the end waits for
// its own rows only.
TEST_F(LocalStopTest, AnEndDoesNotWaitForAPendingRowNotNamed) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    ASSERT_EQ(lamp.name, "lamp_cmd");
    lamp.fail_safe.on_control_loss = FailSafeAction::SAFE;
    lamp.fail_safe.control_loss_after_ns = 0;
    build();
    open_and_run();
    lines_hal_.failing_reads = 1000;
    engine_->scan();
    host_.set(true, detail::ControlRead::DOWN);
    clock_.advance(SECOND_NS);
    engine_->scan();
    constexpr auto PENDING = static_cast<std::int64_t>(FailSafeState::PENDING);
    ASSERT_EQ(tags_.fail_safe(0, 0), PENDING);
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, NONE, failures);
    engine_->scan();
    EXPECT_TRUE(stop_->step(clock_.monotonic_ns()));
    EXPECT_EQ(tags_.fail_safe(0, 0), PENDING);
    const LocalStopReport report = stop_->finish({});
    EXPECT_FALSE(report.timed_out);
    EXPECT_EQ(report.failed + report.not_applied, 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
}

// A stop begun on an engine whose earlier end settled (d2d-2: a reload's
// end given up for the stop; C++ on PR 683): settled only by the cycle that
// takes the stop's own request (#702, D-419). The lamp's `on_shutdown`
// (safe) is written once.
TEST_F(LocalStopTest, AStopAfterAnEndIsSettledByTheCycleThatTakesIt) {
    build();
    open_and_run();
    detail::EndFailureLimit failures;
    ended_with_cycles(failures);
    ASSERT_FALSE(HasFatalFailure());
    LocalStop stop(*engine_, *opener_, clock_);
    stop.begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    EXPECT_FALSE(stop.step(clock_.monotonic_ns()));
    engine_->scan();
    EXPECT_TRUE(stop.step(clock_.monotonic_ns()));
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);  // hold
}

constexpr std::uint32_t LAMP_ROW = 0;  // lamp_cmd, d1's first output
constexpr std::uint32_t HORN_ROW = 1;

// The records of row `row` with event `event`.
std::size_t count_records(const std::vector<FailSafeRecord>& records,
                          std::uint32_t row, detail::FailSafeEvent event) {
    return static_cast<std::size_t>(
        std::ranges::count_if(records, [&](const FailSafeRecord& record) {
            return record.row == row && record.event == event;
        }));
}

// Row `row` went APPLIED under the stop's condition.
bool applied_at_shutdown(const std::vector<FailSafeRecord>& records,
                         std::uint32_t row) {
    return std::ranges::any_of(records, [row](const FailSafeRecord& record) {
        return record.row == row &&
               record.event == detail::FailSafeEvent::STATE &&
               record.to == FailSafeState::APPLIED &&
               record.condition == detail::FailSafeCondition::SHUTDOWN;
    });
}

// #702 (D-419): a stop posted while the cycle that took an earlier end still
// runs, as when a stop comes within one scan cycle of a reload's end. That
// cycle took the end's request and not the stop's: the stop is not done
// after it. The next cycle takes the stop, writes the lamp's `on_shutdown`
// (safe) and journals it; only then is the stop done.
TEST_F(LocalStopTest, AStopPostedInTheCycleThatTookAnEndWaitsForItsOwnRequest) {
    build();
    open_and_run();
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, NONE, failures);
    LocalStop stop(*engine_, *opener_, clock_);
    begin_inside_the_next_cycle(stop);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_FALSE(stop.step(clock_.monotonic_ns()));
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    engine_->scan();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::APPLIED);
    EXPECT_TRUE(stop.step(clock_.monotonic_ns()));
    std::vector<FailSafeRecord> records;
    EXPECT_EQ(finish_keeping(stop, records).not_applied, 0U);
    EXPECT_TRUE(applied_at_shutdown(records, LAMP_ROW));
}

// An end given up by its own request before the stop (ScanRunner's
// abandon_end; D-419): the end no longer narrows anything, and the stop,
// settled by its own request, writes the lamp once.
TEST_F(LocalStopTest, AnEndGivenUpNoLongerNarrowsTheStop) {
    build();
    open_and_run();
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, EVERY, failures);
    engine_->scan();
    ASSERT_TRUE(engine_->fail_safe_ending(LAMP_ROW));
    const std::uint64_t given_up = engine_->cancel_channel_end();
    engine_->scan();
    EXPECT_GE(engine_->stop_progress().taken, given_up);
    EXPECT_FALSE(engine_->fail_safe_ending(LAMP_ROW));
    EXPECT_FALSE(engine_->fail_safe_ending(HORN_ROW));
}

// The stop signal taken after an end ends every row: the end's narrowing,
// both the engine's and each row's, is dropped in the cycle that takes it,
// even with no give-up before it (D-419).
TEST_F(LocalStopTest, TheStopTakenDropsWhatAnEarlierEndNarrowed) {
    build();
    open_and_run();
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, EVERY, failures);
    engine_->scan();
    ASSERT_TRUE(engine_->fail_safe_ending(LAMP_ROW));
    LocalStop stop(*engine_, *opener_, clock_);
    stop.begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    engine_->scan();
    EXPECT_FALSE(engine_->fail_safe_ending(LAMP_ROW));
    EXPECT_FALSE(engine_->fail_safe_ending(HORN_ROW));
}

// A row the stop cannot write after an end of nothing (its device is not
// usable, so its write is held back; D-253) is waited for until the bound
// and journalled NOT_APPLIED: the end left behind hides no row (D-419).
TEST_F(LocalStopTest, ARowNotWrittenAfterAnEndIsJournalledNotApplied) {
    build();
    open_and_run();
    lines_hal_.failing_reads = 1000;
    engine_->scan();
    ASSERT_EQ(link_.device(0).state(), DeviceStatus::DEMOTED);
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, NONE, failures);
    engine_->scan();
    LocalStop stop(*engine_, *opener_, clock_);
    stop.begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    engine_->scan();
    EXPECT_FALSE(stop.step(clock_.monotonic_ns()));
    clock_.advance(detail::LOCAL_STOP_BOUND_NS);
    engine_->scan();
    EXPECT_TRUE(stop.step(clock_.monotonic_ns()));
    std::vector<FailSafeRecord> records;
    const LocalStopReport report = finish_keeping(stop, records);
    EXPECT_TRUE(report.timed_out);
    EXPECT_EQ(report.not_applied, 1U);
    EXPECT_EQ(
        count_records(records, LAMP_ROW, detail::FailSafeEvent::NOT_APPLIED),
        1U);
}

// C++ on PR 703 (D-419): `stop_done(n)` holds only once request n was
// applied, even when a later request is posted while the scan takes them.
// Each round, on a fresh engine whose device is not usable: an end of
// nothing is taken, then one scan cycle runs on its own thread while this
// thread posts an end of every output and, just after, the generation
// limit. The end writes the lamp once whatever the device says; the
// generation limit's write waits for the device. So when the cycle answers
// `stop_done` for the end, the lamp must have been written by it: a pass
// that saw the generation limit and missed the end must not answer for the
// end. The delay before the posts varies, so that the posts fall on
// each part of the cycle's take.
TEST_F(LocalStopTest, AStopDoneImpliesItsRequestWasApplied) {
    constexpr int ROUNDS = 10000;
    constexpr int DELAY_STEPS = 64;
    int answered = 0;
    int unwritten = 0;
    for (int round = 0; round < ROUNDS; ++round) {
        new_engine_demoted();
        ASSERT_FALSE(HasFatalFailure());
        const RaceResult race = race_end_and_limit(round % DELAY_STEPS);
        answered += race.answered ? 1 : 0;
        unwritten += race.answered && !race.written ? 1 : 0;
    }
    EXPECT_EQ(unwritten, 0);
    // Some rounds took the end in that cycle; the others left it for later.
    RecordProperty("answered", answered);
}

// The generation limit's request is numbered as the stop's (D-419): posted
// inside a cycle, it is taken by the next one, which drives every row safe,
// the horn's `hold` included.
TEST_F(LocalStopTest, TheGenerationLimitIsTakenByTheCycleAfterItsRequest) {
    build();
    open_and_run();
    std::uint64_t limit = 0;
    cycle_posting([&] { limit = engine_->request_generation_limit(); });
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_LT(engine_->stop_progress().taken, limit);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);
    engine_->scan();
    EXPECT_GE(engine_->stop_progress().taken, limit);
    EXPECT_FALSE(engine_->stop_progress().settled);  // no stop asked
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 1U);
}

// Of the outputs that are gone, the lamp is written and the horn, which
// holds, is not: it is journalled and logged with its last level known, here
// the one its open found, since nothing wrote it (Q3 on #528; D-411).
TEST_F(LocalStopTest, AGoneOutputThatHoldsIsRecordedAndNotWritten) {
    build();
    open_and_run();
    EXPECT_FALSE(engine_->last_written(OutputAt{}).has_value());
    const detail::ChannelEnd gone{.every = false,
                                  .gone = detail::served_outputs(config_),
                                  .handovers = {}};
    ASSERT_EQ(gone.gone.size(), 2U);
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, gone, failures);
    const LocalStopReport report = run_stop();
    EXPECT_EQ(report.uncontrolled, 1U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);
    const std::vector<std::string> records = logged();
    EXPECT_EQ(count_with(records,
                         "OUTPUT=horn_cmd|EVENT=uncontrolled|"
                         "LEVEL=1"),
              1U);
    EXPECT_EQ(count_with(records,
                         "MESSAGE_ID=io-output-uncontrolled|"
                         "OUTPUT=horn_cmd|LEVEL=1"),
              1U);
    EXPECT_EQ(count_with(records, "io-output-uncontrolled"), 1U);
}

// The level is the last one written OK.
TEST_F(LocalStopTest, TheRecordOfAGoneOutputCarriesItsLastLevel) {
    build();
    open_and_run();
    Order horn_on = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(horn_on));
    engine_->scan();
    ASSERT_TRUE(lines_hal_.lines[HORN_LINE].level);
    const detail::ChannelEnd gone{.every = false,
                                  .gone = detail::served_outputs(config_),
                                  .handovers = {}};
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, gone, failures);
    EXPECT_EQ(run_stop().uncontrolled, 1U);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);
    // What the next generation would request each line at: the horn's order,
    // and the lamp's end value.
    constexpr OutputAt LAMP_CMD{.channel = 0, .device = 0, .output = 0};
    constexpr OutputAt HORN_CMD{.channel = 0, .device = 0, .output = 1};
    EXPECT_EQ(engine_->last_written(HORN_CMD).value_or(RawValue{}).pattern, 1U);
    ASSERT_TRUE(engine_->last_written(LAMP_CMD).has_value());
    EXPECT_EQ(engine_->last_written(LAMP_CMD).value_or(RawValue{}).pattern, 0U);
    EXPECT_EQ(count_with(logged(),
                         "io-output-uncontrolled|OUTPUT=horn_cmd|"
                         "LEVEL=1"),
              1U);
}

// After a write whose result is not known the level is not known either, and
// the next generation asks for none.
TEST_F(LocalStopTest, AWriteOfUnknownResultLeavesNoLevel) {
    build();
    open_and_run();
    Order horn_on = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(horn_on));
    engine_->scan();
    constexpr OutputAt HORN_CMD{.channel = 0, .device = 0, .output = 1};
    ASSERT_TRUE(engine_->last_written(HORN_CMD).has_value());
    lines_hal_.unknown_writes = 1;
    Order again = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(again));
    engine_->scan();
    EXPECT_FALSE(engine_->last_written(HORN_CMD).has_value());
    const detail::ChannelEnd gone{
        .every = false, .gone = {HORN_CMD}, .handovers = {}};
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, gone, failures);
    EXPECT_EQ(run_stop().uncontrolled, 1U);
    EXPECT_EQ(count_with(logged(),
                         "io-output-uncontrolled|OUTPUT=horn_cmd|"
                         "LEVEL=unknown"),
              1U);
}

// An output that stays, ended by a reload through the detach, has a writer
// again: no record.
TEST_F(LocalStopTest, AnEndOfOutputsThatStayRecordsNoneUncontrolled) {
    build();
    open_and_run();
    detail::EndFailureLimit failures;
    stop_->begin_end(clock_.monotonic_ns(), 10 * SECOND_NS, EVERY, failures);
    EXPECT_EQ(run_stop().uncontrolled, 0U);
    EXPECT_EQ(count_with(logged(), "uncontrolled"), 0U);
}

constexpr std::int64_t START = 1000;
constexpr std::int64_t END = START + detail::LOG_LIMIT_PERIOD_NS;

// D-148's rule by output: the first at once, and the rest of the period
// held back.
TEST(EndFailureLimit, HoldsTheRepeatsOfAnOutputForAPeriod) {
    detail::EndFailureLimit limit;
    EXPECT_TRUE(limit.admit("a", START));
    EXPECT_TRUE(limit.admit("b", START));
    EXPECT_FALSE(limit.admit("a", START + 1));
    EXPECT_FALSE(limit.admit("a", END - 1));
    EXPECT_FALSE(limit.due(END - 1).has_value());
}

// The held ones come in one summary, which starts a period of its own; an
// output that was quiet for a period starts afresh.
TEST(EndFailureLimit, SummarisesTheHeldRepeatsOnce) {
    detail::EndFailureLimit limit;
    ASSERT_TRUE(limit.admit("a", START));
    ASSERT_TRUE(limit.admit("b", START));
    ASSERT_FALSE(limit.admit("a", START + 1));
    ASSERT_FALSE(limit.admit("a", END - 1));
    const detail::EndFailureLimit::Held held =
        limit.due(END).value_or(detail::EndFailureLimit::Held{});
    EXPECT_EQ(held.output, "a");
    EXPECT_EQ(held.count, 2U);
    EXPECT_FALSE(limit.due(END).has_value());
    EXPECT_FALSE(limit.admit("a", END + 1));  // the summary's own period
    EXPECT_TRUE(limit.admit("b", END + 1));
}

// The write, then the journal, then the release (the owner's ruling on
// #528): every record is handed out while the lines are still requested.
TEST_F(LocalStopTest, TheJournalIsTakenBeforeTheLinesAreReleased) {
    build();
    open_and_run();
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    engine_->scan();
    ASSERT_TRUE(stop_->step(clock_.monotonic_ns()));
    std::size_t taken = 0;
    std::size_t in_order = 0;  // written before it, and not yet released
    (void)stop_->finish([&](const FailSafeRecord& /*record*/) {
        ++taken;
        const bool held =
            lines_hal_.closes == 0 && lines_hal_.lines[LAMP_LINE].requested;
        in_order += held && lines_hal_.last_safe_call > 0 ? 1U : 0U;
    });
    EXPECT_GT(taken, 0U);
    EXPECT_EQ(in_order, taken);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

TEST_F(LocalStopTest, TheBoundIsTheSmallerOfFiveSecondsAndTheBudgetLeft) {
    build();
    open_and_run();
    lines_hal_.unusable = true;  // every write NOT_WRITTEN: stays PENDING
    const std::int64_t begun = clock_.monotonic_ns();
    stop_->begin(begun, 60 * SECOND_NS);
    engine_->scan();
    EXPECT_FALSE(stop_->step(begun + 5 * SECOND_NS - 1));
    EXPECT_TRUE(stop_->step(begun + 5 * SECOND_NS));
    // A stop budget left smaller than 5 s shortens it.
    LocalStop shorter(*engine_, *opener_, clock_);
    shorter.begin(begun, SECOND_NS);
    EXPECT_FALSE(shorter.step(begun + SECOND_NS - 1));
    EXPECT_TRUE(shorter.step(begun + SECOND_NS));
}

// A write still PENDING at the bound is journalled NOT_APPLIED and logged,
// and left to the stop step (Q1; D-254).
TEST_F(LocalStopTest, AWriteNotAppliedByTheBoundIsJournalledAndLogged) {
    build();
    open_and_run();
    lines_hal_.unusable = true;
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    std::vector<FailSafeRecord> records;
    const LocalStopReport report = run_stop(&records);
    EXPECT_TRUE(report.timed_out);
    EXPECT_EQ(report.not_applied, 1U);
    std::size_t not_applied = 0;
    for (const FailSafeRecord& record : records) {
        not_applied += record.event == FailSafeEvent::NOT_APPLIED ? 1U : 0U;
    }
    EXPECT_EQ(not_applied, 1U);
    EXPECT_EQ(count_with(logged(),
                         "MESSAGE_ID=io-failsafe-not-applied|OUTPUT=lamp_cmd"),
              1U);
    EXPECT_EQ(lines_hal_.closes, 1U);  // closed all the same
}

// --- No order after the stop (A-2) -----------------------------------------

TEST_F(LocalStopTest, EveryOrderAfterTheStopIsAbortedHoldRowsIncluded) {
    build();
    open_and_run();
    Order lamp_on = order_of(LAMP, 0);
    Order horn_on = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(lamp_on));
    ASSERT_TRUE(link_.admit(horn_on));
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    engine_->scan();
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 2U);
    EXPECT_TRUE(aborted(answered[0]));
    EXPECT_TRUE(aborted(answered[1]));
    EXPECT_EQ(lines_hal_.write_calls, 0U);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);
    // The answers were posted in the cycle: its one wake raised the
    // command thread's eventfd (D-265).
    EXPECT_TRUE(woke());
}

// A write made before the cycle that applies the stop completes and is
// answered (R-14); the next order is aborted.
TEST_F(LocalStopTest, AWriteInFlightAtTheStopCompletesAndIsAnswered) {
    build();
    open_and_run();
    Order horn_on = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(horn_on));
    // The stop signal arrives while the cycle runs, after its writes.
    lines_hal_.before_read = [this] {
        stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    };
    engine_->scan();
    lines_hal_.before_read = nullptr;
    const std::optional<detail::Outcome> written = one_outcome();
    EXPECT_TRUE(written.has_value() && written->status == SCADA_RESULT_OK &&
                written->sent);
    Order again = order_of(HORN, 1);
    ASSERT_TRUE(link_.admit(again));
    engine_->scan();
    const std::optional<detail::Outcome> refused = one_outcome();
    EXPECT_TRUE(refused.has_value() && aborted(*refused));
    EXPECT_EQ(lines_hal_.write_calls, 1U);
}

// --- Channels not open, and opening late (E) --------------------------------

TEST_F(LocalStopTest, AChannelNeverOpenedIsNotWaitedFor) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    engine_->scan();
    EXPECT_TRUE(stop_->step(clock_.monotonic_ns()));
    const LocalStopReport report = stop_->finish({});
    EXPECT_FALSE(report.timed_out);
    EXPECT_EQ(report.not_applied, 1U);  // at_start never happened either
    EXPECT_EQ(lines_hal_.closes, 0U);
}

TEST_F(LocalStopTest, NoChannelOpensOnceTheStopHasBegun) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    lines_hal_.failing_open = false;
    EXPECT_EQ(opener_->poll(clock_.monotonic_ns() + 60 * SECOND_NS), NEVER_NS);
    EXPECT_EQ(lines_hal_.opens, 1U);
}

// A state handed over just before the stop, which the scan thread had not
// taken over yet: the first stop cycle takes it over and writes its
// on_shutdown before the close.
TEST_F(LocalStopTest, AStateHandedOverJustBeforeTheStopIsWrittenThenClosed) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    lines_hal_.failing_open = false;
    lines_hal_.lines[LAMP_LINE].level = true;
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns() + 60 * SECOND_NS), NEVER_NS);
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    const LocalStopReport report = run_stop();
    EXPECT_TRUE(opener_->slot(0).adopted());
    EXPECT_EQ(report.unadopted, 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

// --- Write limits at the stop (C)
// ---------------------------------------------

class LocalStopBudgetTest : public LocalStopTest {
protected:
    void SetUp() override {
        set_up("write_limits: { max_per_day: 1 }, ");
        budgets_.emplace(config_.channels);
        build(&*budgets_);
        slot_ = budgets_->slot_of(0, 0, 0);
        ASSERT_NE(slot_, detail::NO_BUDGET);
    }
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): as above
    std::optional<detail::FailSafeBudgets> budgets_;
    std::uint32_t slot_ = detail::NO_BUDGET;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// The command thread is joined: the main thread's step() serves the
// budget, and the granted write goes out.
TEST_F(LocalStopBudgetTest, TheStopServesTheBudgetAndTheWriteGoesOut) {
    open_and_run();
    stop_->set_budget_server([this](std::int64_t now) {
        if (budgets_->state(slot_) == detail::BudgetSlot::WANTED) {
            (void)budgets_->grant(slot_, now + SECOND_NS);
        }
    });
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    const LocalStopReport report = run_stop();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(report.failed, 0U);
    EXPECT_FALSE(report.timed_out);
}

// The day's budget is spent: the write is FAILED and logged at ERROR (3),
// as the stop step's io-safe-write-failed is (the committee on PR 468), not
// waited for until the bound.
TEST_F(LocalStopBudgetTest, ASpentBudgetFailsTheWriteAndLogsIt) {
    open_and_run();
    stop_->set_budget_server([this](std::int64_t /*now*/) {
        if (budgets_->state(slot_) == detail::BudgetSlot::WANTED) {
            (void)budgets_->spend(slot_);
        }
    });
    stop_->begin(clock_.monotonic_ns(), 10 * SECOND_NS);
    const LocalStopReport report = run_stop();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_TRUE(report.failed == 1U && !report.timed_out);
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::FAILED);
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(
        count_with(lines, "MESSAGE_ID=io-failsafe-stop-failed|OUTPUT=lamp_cmd"),
        1U);
    EXPECT_EQ(count_with(lines,
                         "L3|output's fail-safe write failed at the "
                         "stop|MESSAGE_ID=io-failsafe-stop-failed"),
              1U);
}

// A scan runner whose scan thread runs tree()'s channel, with no tag file and
// its log's records in `logged`. The clock stands still.
class ScanRunnerEnd : public ::testing::Test {
protected:
    void SetUp() override {
        make_log();
        compiled_ = compile_with(hal_, tree());
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
        thread_ = runner_.make_writer(nullptr, std::nullopt, clock_,
                                      &scada_tag_write);
        ASSERT_TRUE(thread_->start().ok());
        ASSERT_TRUE(runner_
                        .assign(*thread_, compiled_.config.channels, clock_, 0,
                                queue_, nullptr)
                        .ok());
        scan().begin(one_channel_begin());
        ASSERT_EQ(runner_.poll(clock_.monotonic_ns()), NEVER_NS);
        ASSERT_TRUE(eventually([&] { return scan().counts(0).reads > 0; }));
    }

    void TearDown() override {
        if (thread_ != nullptr) {
            join();
        }
        runner_.release();
    }

    // Begins `end` and lets the scan's cycles carry it out, then joins it.
    void run_end(detail::ChannelEnd end) {
        end_ = std::move(end);
        ASSERT_TRUE(runner_.begin_end(clock_.monotonic_ns(), SECOND_NS, end_,
                                      failures_));
        EXPECT_TRUE(eventually(
            [&] { return runner_.step_end(clock_.monotonic_ns()); }));
        join();
    }

    [[nodiscard]] std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    // The records the main thread's log queue holds.
    [[nodiscard]] virtual std::size_t queue_records() const { return 16; }

    // The scan ends with nothing begun, as at a failed start.
    void end_scan() { join(); }

    // The scan published row `row` APPLIED.
    [[nodiscard]] bool applied(std::uint32_t row) {
        return eventually([&] {
            return scan().engine()->fail_safe_state(row) ==
                   detail::FailSafeState::APPLIED;
        });
    }

    [[nodiscard]] TestLines& hal_lines() { return lines_hal_; }
    [[nodiscard]] detail::ScanRunner& runner() { return runner_; }
    [[nodiscard]] detail::ScanEngine& engine() { return *scan().engine(); }
    [[nodiscard]] std::int64_t clock_now() const {
        return clock_.monotonic_ns();
    }

private:
    void make_log() {
        Result<Logger> logger = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        ASSERT_TRUE(logger.ok());
        logger_ = std::make_unique<Logger>(std::move(logger).value());
        Result<std::shared_ptr<LogQueue>> queue =
            logger_->make_queue(queue_records());
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
    }

    [[nodiscard]] detail::ScanThread& scan() {
        return dynamic_cast<detail::ScanThread&>(*thread_);
    }

    void join() {
        thread_->request_stop();
        EXPECT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
    }

    TestLines lines_hal_;
    TestHal hal_{lines_hal_};
    HalCompiled compiled_;
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    StepClock clock_;
    // Borrowed by the runner until its release.
    detail::ChannelEnd end_;
    detail::EndFailureLimit failures_;
    detail::ScanRunner runner_{hal_, SECOND_NS / 1'000, nullptr};
    std::unique_ptr<detail::ChannelThread> thread_;
};

// The scan runner ends what it began (the owner's ruling on #528): at its
// close_all every journal record of the end is posted to the log before the
// first line is released: the scan's own, the lamp's safe write, and the
// one the end makes, the horn's, which is held and served no longer.
TEST_F(ScanRunnerEnd, TheJournalIsPostedBeforeTheLinesAreReleased) {
    run_end({.every = true,
             .gone = {{.channel = 0, .device = 0, .output = 1}},
             .handovers = {}});
    // Nothing posted yet: what the close sees is close_all's own.
    ASSERT_EQ(count_with(logged(), "io-failsafe"), 0U);
    std::vector<std::string> at_close;
    hal_lines().before_close = [&] { at_close = logged(); };
    EXPECT_EQ(runner().close_all(), 0U);
    hal_lines().before_close = nullptr;
    EXPECT_EQ(hal_lines().closes, 1U);
    EXPECT_EQ(count_with(at_close, "TO=applied"), 1U);
    EXPECT_EQ(count_with(at_close, "EVENT=uncontrolled"), 1U);
    EXPECT_EQ(at_close, logged());
}

// A reload's end given up for a stop (d2d-2): the runner gives it up in the
// engine too, by a request of its own that the scan takes (#702, D-419),
// so that the end no longer narrows what the stop waits for and journals.
TEST_F(ScanRunnerEnd, AnEndGivenUpIsGivenUpInTheEngine) {
    static const detail::ChannelEnd NOTHING{};
    static detail::EndFailureLimit failures;
    ASSERT_TRUE(runner().begin_end(clock_now(), SECOND_NS, NOTHING, failures));
    EXPECT_TRUE(eventually([&] { return runner().step_end(clock_now()); }));
    const std::uint64_t end = engine().stop_progress().taken;
    ASSERT_GT(end, 0U);
    runner().abandon_end();
    EXPECT_TRUE(
        eventually([&] { return engine().stop_progress().taken > end; }));
}

// A scan runner whose tree() channel runs on a helper (D-359), with a gate
// in the test HAL's read: a GONE answered after the scan's last cycle, as a
// generation change joins it (D-406); or, for an order in the exchange at a
// rebuild, an OK (D-420). The channel has an order link.
class ScanRunnerKeep : public ::testing::Test {
protected:
    void SetUp() override {
        make_log();
        ASSERT_FALSE(HasFatalFailure());
        compiled_ = compile_with(hal_, tree());
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
        next_ = compile_with(hal_, next_tree());
        ASSERT_TRUE(next_.status.ok()) << next_.errors;
        start();
        ASSERT_FALSE(HasFatalFailure());
        kept_.plan(compiled_.config, detail::served_outputs(compiled_.config));
        // The lines the next configuration takes over, as the driver gives
        // them at the load (D-404): its channel takes c1's.
        std::vector<detail::LineHandOver> handovers;
        EXPECT_TRUE(gone_lines(compiled_.config, next_.config, hal_, handovers)
                        .empty());
        ASSERT_EQ(handovers.size(), 1U);
        kept_.correspond(std::move(handovers));
    }

    // The scan thread, its channel on a helper, scanning.
    void start() {
        lines_hal_.placement.helper = true;
        // Set before any helper runs: only `armed_` changes from here on.
        lines_hal_.before_read = [this] { gate(false); };
        lines_hal_.before_write = [this] { gate(true); };
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get(), detail::OrderWake::POLLED).ok());
        thread_ = runner_.make_writer(nullptr, std::nullopt, clock_,
                                      &scada_tag_write);
        ASSERT_TRUE(thread_->start().ok());
        ASSERT_TRUE(runner_
                        .assign(*thread_, compiled_.config.channels, clock_, 0,
                                queue_, nullptr)
                        .ok());
        scan().begin(linked_begin());
        ASSERT_EQ(runner_.poll(clock_.monotonic_ns()), NEVER_NS);
        ASSERT_TRUE(eventually([&] { return scan().counts(0).reads > 0; }));
    }

    void TearDown() override {
        open_gate();
        join_scan();
        (void)runner_.close_all();
        kept_.end();
        runner_.release();
        if (next_thread_ != nullptr) {
            next_thread_->request_stop();
            EXPECT_TRUE(
                eventually([&] { return next_thread_->join_if_returned(); }));
            (void)next_runner_.close_all();
            next_runner_.release();
        }
    }

    // The next generation's tree: the horn has no safe value, so a reopen
    // requests it as it is (D-351).
    static std::string next_tree() {
        std::string made = tree();
        const std::string safe = "name: horn_cmd, area: a, safe_state: off, ";
        made.replace(made.find(safe), safe.size(),
                     "name: horn_cmd, area: a, safe_state: hold, ");
        return made;
    }

    // The next generation (D-355): its runner opens the channel, as the
    // kept lines name it, and its scan takes the state over and reads.
    // The next generation's scan thread, started, its channels assigned.
    void start_next() {
        next_thread_ = next_runner_.make_writer(nullptr, std::nullopt, clock_,
                                                &scada_tag_write);
        ASSERT_TRUE(next_thread_->start().ok());
        ASSERT_TRUE(next_runner_
                        .assign(*next_thread_, next_.config.channels, clock_, 0,
                                queue_, nullptr)
                        .ok());
    }
    // A generation change that hands the live channel over (D-404), in the
    // driver's order (poll_local): reconfigure, the seeds, then the states;
    // the next scan takes it over as HANDED, on a helper, and reads.
    void hand_to_next() {
        join_scan();
        runner_.keep(kept_);
        kept_.hand_over(next_.config);
        ASSERT_TRUE(kept_.reopens().empty());  // live: handed, not reopened
        start_next();
        ASSERT_FALSE(HasFatalFailure());
        std::uint64_t failures = 0;
        kept_.reconfigure(next_.config, failures);
        ASSERT_EQ(failures, 0U);
        for (const detail::KeptLines::SeedAt& seeded : kept_.take_seeds()) {
            next_runner_.seed(seeded.place, seeded.seed);
        }
        std::vector<detail::KeptLines::Handed> handed = kept_.take_handed();
        ASSERT_EQ(handed.size(), 1U);
        ASSERT_EQ(next_runner_.adopt_handed(handed.front().index,
                                            std::move(handed.front().state)),
                  nullptr);
        kept_.close();
        next_scan().begin(one_channel_begin());
        (void)next_runner_.poll(clock_.monotonic_ns());
        ASSERT_TRUE(
            eventually([&] { return next_scan().counts(0).reads > 0; }));
    }
    // After a GONE on the next generation's channel: the scan takes it, the
    // main thread takes the state back and closes it, then opens the
    // channel again at the maximum back-off from then (13.5), polled past.
    void closed_and_reopened() {
        ASSERT_TRUE(
            eventually([&] { return next_scan().counts(0).gone == 1U; }));
        ASSERT_TRUE(eventually([&] {
            (void)next_runner_.poll(clock_.monotonic_ns());
            return lines_hal_.closes == 1U;
        }));
        const std::int64_t back_off =
            next_.config.channels.at(0).connection.reconnect_max_ns;
        ASSERT_TRUE(eventually([&] {
            (void)next_runner_.poll(clock_.monotonic_ns() + back_off);
            return lines_hal_.reopens == 1U;
        }));
    }
    [[nodiscard]] detail::ScanThread& next_scan() {
        return dynamic_cast<detail::ScanThread&>(*next_thread_);
    }
    void run_next_generation() {
        start_next();
        ASSERT_FALSE(HasFatalFailure());
        for (const std::size_t index : kept_.reopens()) {
            next_runner_.reopen_next(index);
        }
        auto& scan = dynamic_cast<detail::ScanThread&>(*next_thread_);
        scan.begin(one_channel_begin());
        (void)next_runner_.poll(clock_.monotonic_ns());
        ASSERT_TRUE(eventually([&] { return scan.counts(0).reads > 0; }));
        // The main thread logs the outputs reopened as they were.
        ASSERT_TRUE(eventually([&] {
            (void)next_runner_.poll(clock_.monotonic_ns());
            return count_with(logged(), "io-output-level-uncertain") > 0;
        }));
    }
    [[nodiscard]] std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    // Handed over to `next_`, the channel is a REOPEN and no output of it
    // opens at the level written last.
    [[nodiscard]] ::testing::AssertionResult reopened() {
        kept_.hand_over(next_.config);
        if (kept_.reopens().size() != 1 || kept_.reopens().front() != 0) {
            return ::testing::AssertionFailure() << "not named a reopen";
        }
        for (const CompiledOutput& output :
             next_.config.channels.at(0).devices.at(0).outputs) {
            if (output.fail_safe.at_start == AtStart::LEVEL) {
                return ::testing::AssertionFailure() << output.name << " LEVEL";
            }
        }
        return ::testing::AssertionSuccess();
    }

    // See below.
    [[nodiscard]] std::vector<detail::Outcome> answers_at_a_rebuild(bool gone);

    // The lamp's order in the exchange (`in_the_exchange`), then the scan
    // paused for a rebuild: its ticket, none if either failed.
    [[nodiscard]] std::optional<std::uint64_t> paused_with_the_order(
        bool gone) {
        if (!eventually([&] {
                return link_.device(0).state() == DeviceStatus::RUNNING;
            })) {
            return std::nullopt;
        }
        const std::optional<std::uint64_t> ticket = in_the_exchange(gone);
        if (!ticket.has_value() || !runner_.pause() ||
            !eventually([&] { return runner_.paused(); })) {
            return std::nullopt;
        }
        return ticket;
    }
    // Every answer the link posts until the first, then a few cycles more of
    // the rebuilt scan: nothing answers an order twice.
    [[nodiscard]] std::vector<detail::Outcome> answers_while_running() {
        std::vector<detail::Outcome> answers;
        const auto take = [&] {
            const std::vector<detail::Outcome> more = outcomes();
            answers.insert(answers.end(), more.begin(), more.end());
            return !answers.empty();
        };
        EXPECT_TRUE(eventually(take));
        const std::uint64_t cycles = scan().progress();
        EXPECT_TRUE(eventually([&] { return scan().progress() > cycles + 3; }));
        (void)take();
        return answers;
    }

    // tree()'s one channel, with the order link.
    [[nodiscard]] std::vector<detail::ScanBegin> linked_begin() {
        std::vector<detail::ScanBegin> begins = one_channel_begin();
        begins.front().link = &link_;
        return begins;
    }

    // A rebuild in place onto `next_` (D-404), in the driver's order
    // (rebuild_local): the scan paused, the helpers joined and the lines
    // kept, the new records, the states handed into them, then the rebuild;
    // polled until the main thread sees it run.
    void rebuild_in_place() {
        runner_.keep(kept_);
        (void)runner_.finish_reload_end();
        kept_.hand_over(next_.config);
        ASSERT_TRUE(runner_.prepare_rebuild(next_.config.channels).ok());
        std::uint64_t failures = 0;
        kept_.reconfigure(next_.config, failures);
        ASSERT_EQ(failures, 0U);
        for (const std::size_t index : kept_.reopens()) {
            runner_.reopen_next(index);
        }
        for (const detail::KeptLines::SeedAt& seeded : kept_.take_seeds()) {
            runner_.seed(seeded.place, seeded.seed);
        }
        for (detail::KeptLines::Handed& handed : kept_.take_handed()) {
            ASSERT_EQ(
                runner_.adopt_handed(handed.index, std::move(handed.state)),
                nullptr);
        }
        kept_.close();
        ASSERT_TRUE(runner_
                        .start_rebuild(next_.config.channels, linked_begin(),
                                       {}, 0, nullptr, 0)
                        .ok());
        ASSERT_TRUE(eventually([&] {
            (void)runner_.poll(clock_.monotonic_ns());
            return !runner_.rebuilding();
        }));
    }

    // The lamp's order, on.
    [[nodiscard]] Order lamp_on() {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = LAMP;
        made.output = 0;
        made.list = OrderList::ON;
        made.epoch = link_.device(0).epoch();
        made.request.source = SCADA_SOURCE_OPERATOR;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10 * SECOND_NS;
        made.value.written = bool_value(true);
        return made;
    }
    [[nodiscard]] std::vector<detail::Outcome> outcomes() {
        std::vector<detail::Outcome> taken;
        detail::Outcome outcome{};
        while (link_.take_outcome(outcome)) {
            taken.push_back(outcome);
        }
        return taken;
    }
    // The lamp's order in the helper's exchange: its write_outputs call
    // waits in the gate, answering OK once opened, or with `gone` GONE.
    // Its ticket.
    [[nodiscard]] std::optional<std::uint64_t> in_the_exchange(bool gone) {
        close_gate();
        arm(gone, true);
        Order order = lamp_on();
        if (!link_.admit(order) || !eventually([&] { return in_gate(); })) {
            return std::nullopt;
        }
        return order.ticket;
    }

    // The helper's next read waits in the gate, then answers GONE, or with
    // `gone` false OK.
    // With `at_write`, its next write_outputs call waits instead (and, with
    // `gone`, answers GONE).
    void arm(bool gone = true, bool at_write = false) {
        gone_at_gate_ = gone;
        gate_at_write_ = at_write;
        armed_.store(true);
    }
    [[nodiscard]] bool in_gate() {
        const std::scoped_lock lock(mutex_);
        return waiting_;
    }
    void open_gate() {
        {
            const std::scoped_lock lock(mutex_);
            open_ = true;
        }
        opened_.notify_all();
    }
    // Shut again, for the next arm; no read waits in it.
    void close_gate() {
        const std::scoped_lock lock(mutex_);
        open_ = false;
        waiting_ = false;
    }

    // The generation change's join of the scan thread (DI 9.2 step 6).
    void join_scan() {
        if (joined_) {
            return;
        }
        joined_ = true;
        thread_->request_stop();
        EXPECT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
    }
    [[nodiscard]] detail::ScanThread& scan() {
        return dynamic_cast<detail::ScanThread&>(*thread_);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    TestLines lines_hal_;
    TestHal hal_{lines_hal_};
    // The system's: the join's bound reads the helper's call start on the
    // monotonic clock (ScanRunner::wait_for).
    SystemClock clock_;
    detail::ScanRunner runner_{hal_, SECOND_NS / 1'000, nullptr};
    detail::KeptLines kept_{hal_, clock_, nullptr};
    HalCompiled next_;
    detail::ScanRunner next_runner_{hal_, SECOND_NS / 1'000, nullptr};
    std::unique_ptr<detail::ChannelThread> next_thread_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 1};
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)

private:
    void make_log() {
        Result<Logger> logger = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        ASSERT_TRUE(logger.ok());
        logger_ = std::make_unique<Logger>(std::move(logger).value());
        Result<std::shared_ptr<LogQueue>> queue = logger_->make_queue(16);
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
    }

    // On the helper thread, at the start of each read.
    void gate(bool write_call) {
        if (!armed_.load() || write_call != gate_at_write_ ||
            !armed_.exchange(false)) {
            return;
        }
        std::unique_lock lock(mutex_);
        waiting_ = true;
        opened_.wait(lock, [this] { return open_; });
        if (gone_at_gate_) {
            lines_hal_.gone.store(true);  // this read answers GONE
        }
    }

    HalCompiled compiled_;
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    std::unique_ptr<detail::ChannelThread> thread_;
    bool joined_ = false;
    std::atomic<bool> armed_{false};
    // Both set before `armed_`, read after it.
    bool gone_at_gate_ = true;
    bool gate_at_write_ = false;
    std::uint64_t tickets_ = 0;
    std::mutex mutex_;
    std::condition_variable opened_;
    bool waiting_ = false;
    bool open_ = false;
};

// The blocker on the f2 plan (D-406): the helper answers GONE once the scan
// is joined, so no scan cycle takes it. keep() takes it first: the channel
// is held gone, never as live: no call on it but its close, and its open
// under the next configuration is a REOPEN, never at LEVEL.
TEST_F(ScanRunnerKeep, AGoneTheScanNeverTookIsHeldGoneAndReopened) {
    arm();
    ASSERT_TRUE(eventually([&] { return in_gate(); }));
    join_scan();  // the scan's last cycle is behind it
    open_gate();  // the helper's read answers GONE, after that cycle
    runner_.keep(kept_);
    EXPECT_EQ(scan().counts(0).gone, 0U);  // never taken by the scan
    EXPECT_TRUE(reopened());
    const std::uint32_t safe_before = lines_hal_.lines[LAMP_LINE].safe_writes;
    kept_.close();
    // The lamp's on_shutdown is safe, but a gone line is only closed.
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, safe_before);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(lines_hal_.calls_after_close, 0U);
}

// A GONE the scan took gives the state back before the join: the channel is
// held gone with no state (the opener closes it), and reopened too.
TEST_F(ScanRunnerKeep, AGoneTheScanTookIsHeldGoneAndReopened) {
    lines_hal_.lines[LAMP_LINE].level = true;
    lines_hal_.gone.store(true);
    ASSERT_TRUE(eventually([&] { return scan().counts(0).gone == 1U; }));
    join_scan();
    runner_.keep(kept_);
    EXPECT_TRUE(reopened());
    kept_.close();
    EXPECT_EQ(lines_hal_.closes, 0U);  // not the kept lines' to close
    (void)runner_.close_all();
    EXPECT_EQ(lines_hal_.closes, 1U);
    // Opened under the next configuration as a REOPEN, and taken over as one
    // (the SCADA review of PR 654).
    run_next_generation();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_EQ(lines_hal_.reopens, 1U);
    EXPECT_FALSE(
        lines_hal_.lines[LAMP_LINE].level);  // opened at its safe value
    const std::vector<std::string> lines = logged();
    // The horn, with no safe value, was requested as it was: uncertain,
    // once; the lamp, opened at its safe value, is not.
    EXPECT_EQ(count_with(lines,
                         "io-output-level-uncertain|CHANNEL=c1|"
                         "OUTPUT=horn_cmd"),
              1U);
    EXPECT_EQ(count_with(lines, "OUTPUT=lamp_cmd|EPISODES"), 0U);
    // One `reopen` record, the lamp's, set to its safe value by the open
    // (#640, D-399): its row is new, so it moves from none to none.
    EXPECT_EQ(count_with(lines, "EVENT=reopen"), 1U);
    EXPECT_EQ(count_with(lines,
                         "OUTPUT=lamp_cmd|EVENT=reopen|"
                         "CONDITION=none|FROM=none|TO=none|"),
              1U);
}

// D-420 (#705), C++'s C1 on PR 709: an order in a helper's exchange when
// the scan pauses for a rebuild in place, as when the exchange outlives the
// end's bound. Its result comes in after the scan's last cycle; the main
// thread joins the helper and keeps the line (ScanRunner::keep), then the
// rebuild runs. Every answer the link posts, once the rebuilt scan has run
// on for a few cycles.
std::vector<detail::Outcome> ScanRunnerKeep::answers_at_a_rebuild(bool gone) {
    const std::optional<std::uint64_t> ticket = paused_with_the_order(gone);
    if (!ticket.has_value()) {
        ADD_FAILURE() << "not paused with the order in the exchange";
        return {};
    }
    open_gate();  // the result, after the scan's last cycle
    rebuild_in_place();
    if (HasFatalFailure()) {
        return {};
    }
    std::vector<detail::Outcome> answers = answers_while_running();
    EXPECT_EQ(answers.size(), 1U);
    EXPECT_TRUE(answers.empty() || answers.front().ticket == *ticket);
    EXPECT_TRUE(runner_.release_retired());
    return answers;
}

// The result is left in the mailbox, and the rebuilt thread applies it for
// what it says before the old engine is retired (ScanThread::rebuild_now,
// A4): the write is answered once, OK. Without that the order was lost with
// the old engine: never answered (M3); and answered TIMEOUT, a write that
// was made, had keep taken the result (M8).
TEST_F(ScanRunnerKeep, AnOrderInTheExchangeAtARebuildIsAnsweredByItsResult) {
    const std::vector<detail::Outcome> answers = answers_at_a_rebuild(false);
    ASSERT_EQ(answers.size(), 1U);
    EXPECT_EQ(answers.front().status, SCADA_RESULT_OK);
    EXPECT_TRUE(answers.front().sent);
}

// The result answered GONE: keep takes it and holds the line gone, so the
// old engine must not end the channel again. What the exchange carried is
// answered as at a stall, once: TIMEOUT NO_RESPONSE, sent (M7: never).
TEST_F(ScanRunnerKeep, AnOrderInAGoneExchangeAtARebuildIsAnsweredAsAtAStall) {
    const std::vector<detail::Outcome> answers = answers_at_a_rebuild(true);
    ASSERT_EQ(answers.size(), 1U);
    EXPECT_EQ(answers.front().status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(answers.front().reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_TRUE(answers.front().sent);
}

// f2a meets the hand-over (D-404, D-406; the lead on PR 654): a state
// handed to the next generation is placed again, here on a helper, and
// taken over as HANDED with no open. When its device goes away on that
// helper, the GONE ends the channel as any other: the state is given back,
// the opener closes it once and opens the channel again as a REOPEN.
TEST_F(ScanRunnerKeep, AHandedStateOnAHelperThatGoesAwayIsClosedAndReopened) {
    const std::uint32_t opens_before = lines_hal_.opens;
    hand_to_next();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lines_hal_.opens, opens_before);  // handed: not opened
    EXPECT_EQ(lines_hal_.closes, 0U);
    // Its device goes away under the helper's read.
    lines_hal_.gone.store(true);
    closed_and_reopened();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(lines_hal_.closes, 1U);  // the handed state, once
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_EQ(lines_hal_.opens, opens_before + 1U);
    // Placed on a helper each time: the first generation's open, the
    // hand-over and the reopen.
    EXPECT_EQ(count_with(logged(), "PLACEMENT=helper"), 3U);
}

// The runner with a queue whose half is less than the records left.
class ScanRunnerLastLook : public ScanRunnerEnd {
protected:
    [[nodiscard]] std::size_t queue_records() const override { return 4; }
};

// No look comes after the close, so it takes every record left, not the
// half queue that a look takes (#640, D-399).
TEST_F(ScanRunnerLastLook, TheCloseTakesEveryRecord) {
    runner().generation_limit();
    ASSERT_TRUE(applied(0));
    end_scan();
    ASSERT_EQ(count_with(logged(), "io-failsafe"), 0U);
    EXPECT_EQ(runner().close_all(), 0U);
    // The lamp's: the start, the first write and its answer.
    EXPECT_EQ(count_with(logged(), "io-failsafe|OUTPUT=lamp_cmd"), 3U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
