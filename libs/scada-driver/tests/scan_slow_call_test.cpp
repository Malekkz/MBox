// 13.1's slow calls on the scan thread (driver interface contract 13.1,
// 11.3; D-359, D-410; #107 slice 107-f2b-1): the window that wants a
// channel moved to a helper where the rule is armed, and the counted and
// alarmed slow calls where it is not (`io-slow-calls`). The move itself is
// 107-f2b-2's. Review by a person: fail-safe output behaviour.
#include "channel_opener.h"
#include "channel_thread.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "hal_fixture.h"
#include "helper_mailbox.h"
#include "helper_thread.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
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
using detail::ControlRead;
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

constexpr std::size_t CAPACITY = 8;
constexpr std::int64_t SLOW_NS = 2 * detail::SLOW_HAL_CALL_NS;
constexpr std::chrono::seconds WAIT{30};

// d1 with an input, and with `outputs` an output too, as the other scan
// tests have it. A channel that serves an output is never moved (D-411).
std::string tree(bool outputs = true) {
    if (!outputs) {
        return test::one_device(
            "          - { name: button, address: { line: 3, direction: "
            "input } }\n");
    }
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: safe, after: 0s }, "
           "on_generation_change: hold }\n";
}

// --- The window, on the engine
// ------------------------------------------------------

// The engine over the channel the opener placed on the scan thread, its
// rule armed or not; each slow read takes SLOW_NS on the test's clock.
class SlowCallWindowTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(wake_.valid());
        ASSERT_TRUE(link_.open(wake_.get()).ok());
        lines_.before_read = [this] {
            if (slow_) {
                clock_.advance(SLOW_NS);
            }
        };
        lines_.before_write = [this] {
            if (slow_write_) {
                clock_.advance(SLOW_NS);
            }
        };
        lines_.before_safe = [this] {
            if (slow_safe_) {
                clock_.advance(SLOW_NS);
            }
        };
    }

    // tree(`outputs`) opened with `reason`, the engine built with its rule
    // `armed`, and the state taken over with a fast read.
    void open(bool armed, PlacementReason reason, bool outputs = false) {
        HalCompiled compiled = compile_with(hal_, tree(outputs));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        opener_ =
            std::make_unique<ChannelOpener>(hal_, config_.channels, clock_);
        opener_->set_helper_host(&helpers_);
        lines_.placement.reason = reason;
        lines_.placement.helper = reason == PlacementReason::AUTO_OFF_PLATFORM;
        ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &opener_->slot(0),
                        .mailbox = &opener_->mailbox(0),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(hal_, channels, clock_,
                                       detail::FailSafeSettings{.grace_ns = 0});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
        engine_->arm_slow_rule(armed);
        engine_->scan();
        if (!lines_.placement.helper) {
            ASSERT_EQ(engine_->counts(0).reads, 1U);
        }
    }
    // One cycle whose write_outputs call is slow: an order of the lamp is
    // taken and written in it; with `slow_read`, its read is slow too.
    void slow_write(bool slow_read) {
        Order order{};
        order.ticket = ++tickets_;
        order.device = 0;
        order.point = 1;  // d1's lamp
        order.output = 0;
        order.list = OrderList::ON;
        order.epoch = link_.device(0).epoch();
        order.request.source = SCADA_SOURCE_OPERATOR;
        order.request.expiry_mono_ns = clock_.monotonic_ns() + 10'000'000'000;
        order.value.written = bool_value(true);
        ASSERT_TRUE(link_.admit(order));
        slow_write_ = true;
        slow_ = slow_read;
        engine_->scan();
        slow_write_ = false;
        slow_ = false;
        ASSERT_EQ(counts().orders_written, tickets_);
    }
    // One cycle whose set_safe_state call is slow: control is lost, and the
    // lamp's row writes it safe at once.
    void slow_safe() {
        host_.set(true, ControlRead::DOWN);
        slow_safe_ = true;
        engine_->scan();
        slow_safe_ = false;
        ASSERT_EQ(counts().safe_writes, 1U);
    }
    // One exchange of a helper channel whose read is slow: posted, served
    // by the test as the helper would, and its result applied.
    void slow_helper_read() {
        engine_->scan();
        ASSERT_NE(helpers_.state, nullptr);
        slow_ = true;
        (void)detail::serve_request(hal_, config_.channels.at(0),
                                    *helpers_.state, opener_->mailbox(0),
                                    clock_);
        slow_ = false;
        engine_->scan();
    }
    // `fast` fast cycles, then one whose read is slow.
    void slow_after(std::uint64_t fast) {
        for (std::uint64_t each = 0; each < fast; ++each) {
            engine_->scan();
        }
        slow_ = true;
        engine_->scan();
        slow_ = false;
    }
    [[nodiscard]] detail::ScanCounts counts() const {
        return engine_->counts(0);
    }
    // The slowest scan-thread slow call since the last take (MAX_US).
    [[nodiscard]] std::int64_t slowest() {
        return engine_->take_slow_max_ns(0);
    }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    StepClock clock_;
    RecordingTags tags_;
    ControlHost host_;
    Fd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    OrderLink link_{CAPACITY, 1};
    std::unique_ptr<ChannelOpener> opener_;
    std::unique_ptr<ScanEngine> engine_;
    // Gives a helper channel's state to the test, which serves it.
    class Helpers final : public detail::HelperHost {
    public:
        [[nodiscard]] bool give_to_helper(
            std::size_t /*index*/, HalChannelState& given) noexcept override {
            state = &given;
            return true;
        }
        // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): read by the fixture
        HalChannelState* state = nullptr;
    };
    Helpers helpers_;
    std::uint64_t tickets_ = 0;
    bool slow_ = false;
    bool slow_write_ = false;
    bool slow_safe_ = false;
};

// 3 slow calls within 1,000 cycles, the rule armed: the channel is to move
// (D-410). Two are not enough.
TEST_F(SlowCallWindowTest, ThreeSlowCallsInTheWindowWantAMove) {
    open(true, PlacementReason::AUTO_PLATFORM);
    EXPECT_TRUE(counts().slow_rule_armed);
    EXPECT_TRUE(counts().movable);
    slow_after(0);
    slow_after(10);
    EXPECT_FALSE(counts().move_wanted);
    slow_after(10);
    EXPECT_TRUE(counts().move_wanted);
    EXPECT_EQ(counts().slow_calls, 3U);
    EXPECT_EQ(counts().scan_slow_unarmed, 0U);
}

// The window is 1,000 cycles: the third slow call 999 cycles after the
// first is in it.
TEST_F(SlowCallWindowTest, TheThirdCall999CyclesAfterTheFirstIsInTheWindow) {
    open(true, PlacementReason::AUTO_PLATFORM);
    slow_after(0);
    slow_after(0);
    slow_after(997);  // 999 cycles after the first
    EXPECT_TRUE(counts().move_wanted);
}

// 1,000 cycles apart is out of it; the window slides, so a fourth call
// soon after makes three within it.
TEST_F(SlowCallWindowTest, TheThirdCall1000CyclesAfterTheFirstIsNot) {
    open(true, PlacementReason::AUTO_PLATFORM);
    slow_after(0);
    slow_after(499);  // 500 cycles after the first
    slow_after(499);  // 1,000 cycles after the first
    EXPECT_FALSE(counts().move_wanted);
    slow_after(0);  // 501 cycles after the second
    EXPECT_TRUE(counts().move_wanted);
}

// Each call counts (D-410): a slow write_outputs call is in the window as
// a slow read is.
TEST_F(SlowCallWindowTest, ASlowWriteOutputsCallIsInTheWindow) {
    open(true, PlacementReason::AUTO_PLATFORM, true);
    slow_write(false);
    ASSERT_FALSE(HasFatalFailure());
    slow_after(0);
    EXPECT_FALSE(counts().move_refused);
    slow_after(0);
    // The channel serves an output: the rule held, and the move is refused
    // (D-411).
    EXPECT_TRUE(counts().move_refused);
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_EQ(counts().scan_slow_calls, 3U);
}

// So is a slow set_safe_state call.
TEST_F(SlowCallWindowTest, ASlowSetSafeStateCallIsInTheWindow) {
    open(true, PlacementReason::AUTO_PLATFORM, true);
    slow_safe();
    ASSERT_FALSE(HasFatalFailure());
    slow_after(0);
    EXPECT_FALSE(counts().move_refused);
    slow_after(0);
    EXPECT_TRUE(counts().move_refused);
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_EQ(counts().scan_slow_calls, 3U);
}

// Two slow calls in one cycle count as two (13.1: "calls"; D-410).
TEST_F(SlowCallWindowTest, TwoSlowCallsInOneCycleCountAsTwo) {
    open(true, PlacementReason::AUTO_PLATFORM, true);
    slow_write(true);  // a slow write and a slow read
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(counts().scan_slow_calls, 2U);
    EXPECT_FALSE(counts().move_refused);
    slow_after(0);
    EXPECT_TRUE(counts().move_refused);
}

// A helper's calls may sleep on a bus: they are counted as slow calls, but
// are not the scan thread's, so they are neither the window nor
// `io-slow-calls`' (D-410; the C++ review of PR 660).
TEST_F(SlowCallWindowTest, AHelperChannelsSlowCallsAreNotTheScanThreads) {
    open(true, PlacementReason::AUTO_OFF_PLATFORM);
    for (int each = 0; each < 5; ++each) {
        slow_helper_read();
        ASSERT_FALSE(HasFatalFailure());
    }
    EXPECT_GE(counts().slow_calls, 3U);
    EXPECT_EQ(counts().scan_slow_calls, 0U);
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_EQ(slowest(), 0);
}

// Nor are they `io-slow-calls`' count: that count is the scan thread's
// calls the rule does not count (D-410; the two timing faults).
TEST_F(SlowCallWindowTest, AHelperChannelsSlowCallsAreNotTheRecordsCount) {
    open(true, PlacementReason::AUTO_OFF_PLATFORM);
    for (int each = 0; each < 5; ++each) {
        slow_helper_read();
        ASSERT_FALSE(HasFatalFailure());
    }
    EXPECT_GE(counts().slow_calls, 3U);
    EXPECT_EQ(counts().scan_slow_unarmed, 0U);
}

// Under the normal scheduler (the rule not armed): counted, never wanted.
TEST_F(SlowCallWindowTest, UnarmedSlowCallsAreCountedOnly) {
    open(false, PlacementReason::AUTO_PLATFORM);
    EXPECT_FALSE(counts().slow_rule_armed);
    for (int each = 0; each < 5; ++each) {
        slow_after(0);
    }
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_EQ(counts().slow_calls, 5U);
}

// An explicit `every_cycle` stays on the scan thread whatever its calls
// take: the rule is not armed for it.
TEST_F(SlowCallWindowTest, AnExplicitEveryCycleIsNeverWanted) {
    open(true, PlacementReason::SCAN_EXPLICIT);
    EXPECT_FALSE(counts().slow_rule_armed);
    for (int each = 0; each < 5; ++each) {
        slow_after(0);
    }
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_EQ(counts().slow_calls, 5U);
}

// A channel that serves an output is never moved (D-411; the committee's
// ruling on g3d's Q2): the opener does not make it movable, its slow calls
// are counted and stay `io-slow-calls`' (the rule is not armed for it), and
// a held rule is a refusal, never a wanted move. counts() shows it so.
TEST_F(SlowCallWindowTest, AChannelThatServesAnOutputIsNeverWanted) {
    open(true, PlacementReason::AUTO_PLATFORM, true);
    EXPECT_FALSE(counts().movable);
    EXPECT_FALSE(counts().slow_rule_armed);
    for (int each = 0; each < 5; ++each) {
        slow_after(0);
    }
    EXPECT_FALSE(counts().move_wanted);
    EXPECT_TRUE(counts().move_refused);
    EXPECT_EQ(counts().scan_slow_calls, 5U);
    EXPECT_EQ(counts().scan_slow_unarmed, 5U);
}

// `io-slow-calls`' count is the scan's own, decided at each call (#685): an
// armed, movable channel's slow calls are the window's and not counted;
// unarmed, an explicit `every_cycle`'s and a kept channel's are. The main
// thread reads one count, so a move between two of its reads cannot count
// an armed channel's calls as unarmed.
TEST_F(SlowCallWindowTest, AnArmedChannelsCallsAreNotTheRecordsCount) {
    open(true, PlacementReason::AUTO_PLATFORM);
    slow_after(0);
    slow_after(0);  // two: the rule has not held
    EXPECT_EQ(counts().scan_slow_calls, 2U);
    EXPECT_EQ(counts().scan_slow_unarmed, 0U);
}

TEST_F(SlowCallWindowTest, UnarmedScanCallsAreTheRecordsCount) {
    open(false, PlacementReason::AUTO_PLATFORM);
    for (int each = 0; each < 4; ++each) {
        slow_after(0);
    }
    EXPECT_EQ(counts().scan_slow_unarmed, 4U);
}

TEST_F(SlowCallWindowTest, AnExplicitEveryCyclesCallsAreTheRecordsCount) {
    open(true, PlacementReason::SCAN_EXPLICIT);
    for (int each = 0; each < 4; ++each) {
        slow_after(0);
    }
    EXPECT_EQ(counts().scan_slow_unarmed, 4U);
}

// The same channel without its output is movable, and wanted: the guard is
// the output, not the placement (D-411).
TEST_F(SlowCallWindowTest, TheSameChannelWithoutAnOutputIsWanted) {
    open(true, PlacementReason::AUTO_PLATFORM, false);
    EXPECT_TRUE(counts().movable);
    for (int each = 0; each < 3; ++each) {
        slow_after(0);
    }
    EXPECT_TRUE(counts().move_wanted);
    EXPECT_FALSE(counts().move_refused);
}

// Unarmed, a channel with an output is neither refused nor wanted: the
// rule never held.
TEST_F(SlowCallWindowTest, AnUnarmedChannelWithAnOutputIsNotRefused) {
    open(false, PlacementReason::AUTO_PLATFORM, true);
    for (int each = 0; each < 5; ++each) {
        slow_after(0);
    }
    EXPECT_FALSE(counts().move_refused);
    EXPECT_FALSE(counts().move_wanted);
}

// --- The runner: the records
// ---------------------------------------------------------

// The records a Logger's sink received, as "MESSAGE|KEY=value|...".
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

// MAX_US of the first `io-slow-calls` record, or -1 when there is none or it
// has no such field.
std::int64_t slow_calls_max_us(const std::vector<std::string>& lines) {
    const auto record =
        std::ranges::find_if(lines, [](const std::string& line) {
            return line.find("MESSAGE_ID=io-slow-calls") != std::string::npos;
        });
    if (record == lines.end()) {
        return -1;
    }
    constexpr std::string_view FIELD = "|MAX_US=";
    const std::size_t field_at = record->find(FIELD);
    if (field_at == std::string::npos) {
        return -1;
    }
    return static_cast<std::int64_t>(
        std::stoll(record->substr(field_at + FIELD.size())));
}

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

// What the scan thread is given for tree()'s one channel, without a tag
// file: its context of none refuses every handle.
std::vector<detail::ScanBegin> one_channel_begin(bool outputs = true) {
    const std::size_t point_count = outputs ? 2 : 1;
    const std::size_t output_count = outputs ? 1 : 0;
    std::vector<detail::ScanBegin> begins(1);
    detail::PointHandles& points = begins.front().points;
    points.first = {0};
    points.handles.assign(point_count, 1);
    points.bit_first.assign(point_count, 0);
    points.panels.assign(output_count, SCADA_INVALID_HANDLE);
    points.panel_first = {0};
    points.fail_safes.assign(output_count, SCADA_INVALID_HANDLE);
    begins.front().watch.first = {0};
    begins.front().watch.outputs.resize(output_count);
    return begins;
}

// A scan runner with a scan thread under the normal scheduler (no
// SCHED_FIFO is asked for) on the system's clock, the channel placed on the
// scan thread by `auto`. The test makes reads slow by spinning in them.
class SlowCallRunnerTest : public ::testing::Test {
protected:
    // Started; `assumed`: the tests' assumption of realtime (D-410).
    void start(bool assumed) {
        make_logger();
        ASSERT_FALSE(HasFatalFailure());
        compiled_ = compile_with(hal_, tree(outputs_));
        ASSERT_TRUE(compiled_.status.ok()) << compiled_.errors;
        lines_hal_.placement.reason = helper_
                                          ? PlacementReason::AUTO_OFF_PLATFORM
                                          : PlacementReason::AUTO_PLATFORM;
        lines_hal_.placement.helper = helper_;
        // Set before the scan runs: only `slow_left_` changes from here on.
        lines_hal_.before_read = [this] { spin_if_slow(); };
        launch(assumed);
    }

    // A generation on `runner_`: a new scan thread, assigned and begun.
    void launch(bool assumed) {
        // A queue has one producer: each generation's scan thread its own.
        Result<std::shared_ptr<LogQueue>> scan_made = logger_->make_queue(16);
        ASSERT_TRUE(scan_made.ok());
        scan_queue_ = scan_made.value();
        runner_.assume_realtime_for_tests(assumed);
        thread_ = runner_.make_writer(nullptr, std::nullopt, clock_,
                                      &scada_tag_write);
        ASSERT_TRUE(thread_->start().ok());
        ASSERT_TRUE(runner_
                        .assign(*thread_, compiled_.config.channels, clock_, 0,
                                main_queue_, scan_queue_)
                        .ok());
        scan().begin(one_channel_begin(outputs_));
        ASSERT_EQ(runner_.poll(clock_.monotonic_ns()), NEVER_NS);
        ASSERT_TRUE(eventually([&] { return scan().counts(0).reads > 0; }));
    }

    void make_logger() {
        Result<Logger> logger = Logger::create(
            std::make_unique<LinesSink>(lines_), {.component = "unit-test"});
        ASSERT_TRUE(logger.ok());
        logger_ = std::make_unique<Logger>(std::move(logger).value());
        // One queue per producer: the main thread's here, the scan's at
        // each launch.
        Result<std::shared_ptr<LogQueue>> main_made = logger_->make_queue(16);
        ASSERT_TRUE(main_made.ok());
        main_queue_ = main_made.value();
    }

    // The generation ends as a change does: the scan thread joined, its
    // channels closed, the opener freed; `runner_` stays, as the driver's.
    void end_generation() {
        thread_->request_stop();
        ASSERT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
        (void)runner_.close_all();
        runner_.release();
        thread_.reset();
    }
    // Polled until `part` was logged `count` times; with `open` false, as
    // a stop polls, opening nothing.
    [[nodiscard]] bool polled_until_logged(std::string_view part,
                                           std::size_t count,
                                           bool open = true) {
        return eventually([&] {
            (void)runner_.poll(clock_.monotonic_ns(), open);
            return count_with(logged(), part) >= count;
        });
    }

    // Polled until the scan read `more` times past now.
    [[nodiscard]] bool polled_past_reads(std::uint64_t more) {
        const std::uint64_t reads = scan().counts(0).reads;
        return eventually([&] {
            (void)runner_.poll(clock_.monotonic_ns());
            return scan().counts(0).reads > reads + more;
        });
    }

    void TearDown() override {
        if (thread_ != nullptr) {
            thread_->request_stop();
            EXPECT_TRUE(
                eventually([&] { return thread_->join_if_returned(); }));
            (void)runner_.close_all();
        }
        runner_.release();
    }

    // The next `count` reads are slow; true once the scan has counted that
    // many slow calls.
    [[nodiscard]] bool slow_reads(std::uint64_t count) {
        const std::uint64_t before = scan().counts(0).slow_calls;
        slow_left_.store(count);
        return eventually(
            [&] { return scan().counts(0).slow_calls >= before + count; });
    }
    // Armed and movable: slow reads until 13.1's rule holds (#685). An
    // ordinary read over 1 ms can complete the window with two of them, and
    // a MOVING channel is not read until a poll, so waiting for a third
    // could last the whole wait. What is left is taken back once the rule
    // held: the scan makes no further call, and no helper has the channel
    // before a poll, so no injected slow read reaches the helper.
    [[nodiscard]] bool slow_reads_to_move() {
        slow_left_.store(detail::SLOW_CALLS_TO_MOVE);
        const bool wanted =
            eventually([&] { return scan().counts(0).move_wanted; });
        slow_left_.store(0);
        return wanted;
    }
    [[nodiscard]] detail::ScanThread& scan() {
        return dynamic_cast<detail::ScanThread&>(*thread_);
    }
    [[nodiscard]] std::vector<std::string> logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    SystemClock clock_;
    detail::ScanRunner runner_{hal_, 1'000'000, nullptr};
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)

private:
    // On the scan thread, at the start of each read.
    void spin_if_slow() {
        if (slow_left_.load() == 0) {
            return;
        }
        slow_left_.fetch_sub(1);
        const std::int64_t until = clock_.monotonic_ns() + SLOW_NS;
        while (clock_.monotonic_ns() < until) {
            std::this_thread::yield();
        }
    }

    TestLines lines_hal_;
    TestHal hal_{lines_hal_};
    HalCompiled compiled_;
    Lines lines_;
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> main_queue_;
    std::shared_ptr<LogQueue> scan_queue_;
    std::unique_ptr<detail::ChannelThread> thread_;
    std::atomic<std::uint64_t> slow_left_{0};

protected:
    // Set before start(): the channel placed on a helper by `auto`.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): set by the tests
    bool helper_ = false;
    // Set before start(): tree()'s output with its input; without it, a
    // channel that may move (D-411).
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): set by the tests
    bool outputs_ = false;
};

// Under the normal scheduler the rule is not armed: the slow calls are
// counted and alarmed, `io-slow-calls` with the channel, the count and the
// cycles, and the channel is never wanted on a helper (13.1, 11.3).
TEST_F(SlowCallRunnerTest, UnderTheNormalSchedulerSlowCallsAreLoggedNotMoved) {
    start(false);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads(3));
    (void)runner_.poll(clock_.monotonic_ns());
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-slow-calls|CHANNEL=c1|"), 1U);
    EXPECT_EQ(count_with(lines, "|CYCLES="), 1U);
    // The slowest of them, at least the 2 ms each spun (D-410).
    EXPECT_GE(slow_calls_max_us(lines), 2'000);
    EXPECT_FALSE(scan().counts(0).move_wanted);
    EXPECT_EQ(count_with(lines, "io-realtime-assumed"), 0U);
}

// Limited per channel (D-148): the first record at once, the slow calls of
// the next 10 s held for one summary.
TEST_F(SlowCallRunnerTest, TheRecordsAreLimitedToOnePer10Seconds) {
    start(false);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads(1));
    const std::int64_t first = clock_.monotonic_ns();
    (void)runner_.poll(first);
    ASSERT_TRUE(slow_reads(2));
    (void)runner_.poll(first + 1'000'000'000);
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-slow-calls"), 1U);
    (void)runner_.poll(first + 11'000'000'000);
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-slow-calls"), 2U);
}

// A helper channel's slow calls are not the scan thread's: no
// `io-slow-calls` (D-410; the C++ review of PR 660).
TEST_F(SlowCallRunnerTest, AHelperChannelsSlowCallsAreNotLogged) {
    helper_ = true;
    start(false);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads(3));
    (void)runner_.poll(clock_.monotonic_ns());
    (void)runner_.poll(clock_.monotonic_ns() + 11'000'000'000);
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-slow-calls"), 0U);
    EXPECT_EQ(scan().counts(0).scan_slow_calls, 0U);
    EXPECT_FALSE(scan().counts(0).move_wanted);
}

// The tests' assumption of realtime (D-410) arms the rule without
// SCHED_FIFO: it is logged at the scan's start, the real policy is not
// changed, and 3 slow calls want the move. They are the window's, not
// `io-slow-calls`': the move is `io-channel-moved`'s (D-410; f2b-1 logged
// them until the move was built).
TEST_F(SlowCallRunnerTest, TheTestsAssumptionArmsTheRuleAndIsLogged) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(scan().counts(0).slow_rule_armed);
    ASSERT_TRUE(slow_reads_to_move());
    EXPECT_TRUE(eventually([&] { return scan().counts(0).move_wanted; }));
    (void)runner_.poll(clock_.monotonic_ns());
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-realtime-assumed"), 1U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-slow-calls"), 0U);
    bool applied = true;
    ASSERT_TRUE(detail::ScanThread::realtime_decided(&scan(), applied));
    EXPECT_FALSE(applied);  // the real policy, unchanged
}

// One `io-channel-moved` of c1, with the window of 3 slow calls and its
// helper's thread.
void expect_moved_to_h0(const std::vector<std::string>& lines) {
    EXPECT_EQ(count_with(lines,
                         "MESSAGE_ID=io-channel-moved|CHANNEL=c1|"
                         "SLOW_CALLS=3|CYCLES="),
              1U);
    const auto moved = std::ranges::find_if(lines, [](const std::string& line) {
        return line.find("MESSAGE_ID=io-channel-moved") != std::string::npos;
    });
    ASSERT_NE(moved, lines.end());
    EXPECT_NE(moved->find("|THREAD=io.h0"), std::string::npos) << *moved;
}

// 13.1's move with the tests' assumption (D-410): the main thread's poll
// gives the channel to its helper and logs `io-channel-moved` once, with
// the window and the helper's thread; the reads go on, on the helper.
TEST_F(SlowCallRunnerTest, AnArmedChannelMovesToItsHelperAndIsLoggedOnce) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(polled_until_logged("MESSAGE_ID=io-channel-moved", 1));
    expect_moved_to_h0(logged());
    EXPECT_TRUE(polled_past_reads(3));
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-channel-moved"), 1U);
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-slow-calls"), 0U);
}

// The bound (D-410, Q2's condition 1): the main thread's first poll after
// the scan set the channel MOVING gives it to its helper. The main thread
// polls once per heartbeat period, so the channel is MOVING for one at
// most.
TEST_F(SlowCallRunnerTest, TheFirstPollAfterMovingTakesTheMove) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(eventually([&] { return scan().counts(0).move_wanted; }));
    // Past the end of the cycle the rule held in: the slot is MOVING.
    const std::uint64_t held = scan().counts(0).cycles;
    ASSERT_TRUE(
        eventually([&] { return scan().counts(0).cycles >= held + 2; }));
    EXPECT_EQ(count_with(logged(), "MESSAGE_ID=io-channel-moved"), 0U);
    (void)runner_.poll(clock_.monotonic_ns());
    expect_moved_to_h0(logged());
    EXPECT_TRUE(polled_past_reads(3));
}

// A helper that cannot be had (D-410's choice (a)), its cause the test's.
detail::HelperStart no_memory(
    std::unique_ptr<detail::HelperThread>& /*helper*/,
    const detail::HelperThread::Setup& /*setup*/) noexcept {
    return detail::HelperStart::NO_MEMORY;
}
detail::HelperStart no_thread(
    std::unique_ptr<detail::HelperThread>& /*helper*/,
    const detail::HelperThread::Setup& /*setup*/) noexcept {
    return detail::HelperStart::NO_THREAD;
}

// The move found no helper: one WARNING naming `reason`, no move and no
// helper, and the channel stays on the scan thread, never moved again in
// this generation however often the rule holds.
void expect_stayed(const std::vector<std::string>& lines,
                   std::string_view reason) {
    EXPECT_EQ(count_with(lines, std::string(
                                    "MESSAGE_ID=io-channel-placement|"
                                    "CHANNEL=c1|PLACEMENT=scan|WHY=move_failed|"
                                    "REASON=")
                                    .append(reason)),
              1U);
    EXPECT_EQ(count_with(lines, "WHY=move_failed"), 1U);
    EXPECT_EQ(count_with(lines, "WHY=moved"), 0U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-channel-moved"), 0U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-helper-started"), 0U);
}

// No helper for want of memory: REASON `out of memory` (D-410).
TEST_F(SlowCallRunnerTest, AMoveWithNoMemoryForAHelperStaysAndSaysSo) {
    runner_.start_helpers_for_tests(&no_memory);
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(polled_until_logged("WHY=move_failed|REASON=", 1));
    // The scan clears movable at its next cycle, after the main thread's
    // record (#685): a wait, which still fails if it is never cleared.
    EXPECT_TRUE(eventually([&] { return !scan().counts(0).movable; }));
    ASSERT_TRUE(slow_reads(3));
    EXPECT_TRUE(polled_past_reads(3));
    expect_stayed(logged(), "out of memory");
}

// No helper because its thread could not be created: REASON `thread
// creation failed` (D-410).
TEST_F(SlowCallRunnerTest, AMoveWhoseHelperThreadFailsStaysAndSaysSo) {
    runner_.start_helpers_for_tests(&no_thread);
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(polled_until_logged("WHY=move_failed|REASON=", 1));
    // The scan clears movable at its next cycle, after the main thread's
    // record (#685): a wait, which still fails if it is never cleared.
    EXPECT_TRUE(eventually([&] { return !scan().counts(0).movable; }));
    ASSERT_TRUE(slow_reads(3));
    EXPECT_TRUE(polled_past_reads(3));
    expect_stayed(logged(), "thread creation failed");
}

// One refusal of c1's move for its outputs, and no move or helper.
void expect_refused_once(const std::vector<std::string>& lines) {
    EXPECT_EQ(count_with(lines,
                         "MESSAGE_ID=io-slow-call-move-refused|"
                         "CHANNEL=c1|REASON=outputs"),
              1U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-slow-call-move-refused"), 1U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-channel-moved"), 0U);
    EXPECT_EQ(count_with(lines, "PLACEMENT=helper"), 0U);
}

// A channel that serves an output, its rule armed, stays on the scan thread
// (D-411): its slow calls are `io-slow-calls`', as an unarmed channel's,
// and the refusal is logged once, `io-slow-call-move-refused` with
// REASON=outputs, however often the rule holds again. Nothing moves.
TEST_F(SlowCallRunnerTest,
       AChannelWithAnOutputIsNotMovedAndTheRefusalIsLoggedOnce) {
    outputs_ = true;
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads(3));
    ASSERT_TRUE(polled_until_logged("MESSAGE_ID=io-slow-call-move-refused", 1));
    ASSERT_TRUE(polled_until_logged("MESSAGE_ID=io-slow-calls", 1));
    ASSERT_TRUE(slow_reads(3));
    EXPECT_TRUE(polled_past_reads(3));
    expect_refused_once(logged());
    EXPECT_FALSE(scan().counts(0).move_wanted);
    EXPECT_FALSE(scan().counts(0).movable);
}

// A poll that opens nothing, as the stop's and a channel end's, still
// takes the move (D-410): the bound holds through them.
TEST_F(SlowCallRunnerTest, APollThatOpensNothingStillTakesTheMove) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    EXPECT_TRUE(polled_until_logged("MESSAGE_ID=io-channel-moved", 1, false));
}

// The move lasts until the process restarts (D-410, Q2's fourth
// condition): the next generation on the same runner places the channel on
// a helper, WHY `moved`, though its placement says the scan thread, and
// does not log the move again.
TEST_F(SlowCallRunnerTest, AMovedChannelStaysOnAHelperInTheNextGeneration) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(polled_until_logged("MESSAGE_ID=io-channel-moved", 1));
    end_generation();
    ASSERT_FALSE(HasFatalFailure());
    launch(true);
    ASSERT_FALSE(HasFatalFailure());
    const std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines,
                         "MESSAGE_ID=io-channel-placement|CHANNEL=c1|"
                         "PLACEMENT=helper|WHY=moved|"),
              1U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-helper-started"), 2U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-channel-moved"), 1U);
}

// THREAD `none` names no thread: the next generation's `io-helper-started`
// for c1, after that record, does (11.3; SCADA's ruling (b)).
void expect_named_after_none(const std::vector<std::string>& lines) {
    const auto moved = std::ranges::find_if(lines, [](const std::string& line) {
        return line.find("MESSAGE_ID=io-channel-moved|CHANNEL=c1|") !=
                   std::string::npos &&
               line.find("|THREAD=none") != std::string::npos;
    });
    const auto started =
        std::ranges::find_if(lines, [](const std::string& line) {
            return line.find(
                       "MESSAGE_ID=io-helper-started|CHANNEL=c1|"
                       "THREAD=io.h0") != std::string::npos;
        });
    ASSERT_NE(moved, lines.end());
    ASSERT_NE(started, lines.end());
    EXPECT_LT(moved, started);
}

// A channel the scan set MOVING when its generation ended, before a poll
// gave it to its helper: the end logs the move with THREAD `none`, and the
// next generation places it on a helper (D-410).
TEST_F(SlowCallRunnerTest, AChannelMovingAtItsGenerationsEndIsMovedByTheNext) {
    start(true);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(slow_reads_to_move());
    ASSERT_TRUE(eventually([&] { return scan().counts(0).move_wanted; }));
    end_generation();  // no poll since: the slot is MOVING
    ASSERT_FALSE(HasFatalFailure());
    std::vector<std::string> lines = logged();
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-channel-moved|CHANNEL=c1|"), 1U);
    EXPECT_EQ(count_with(lines, "|THREAD=none"), 1U);
    launch(true);
    ASSERT_FALSE(HasFatalFailure());
    lines = logged();
    EXPECT_EQ(count_with(lines,
                         "MESSAGE_ID=io-channel-placement|CHANNEL=c1|"
                         "PLACEMENT=helper|WHY=moved|"),
              1U);
    EXPECT_EQ(count_with(lines, "MESSAGE_ID=io-channel-moved"), 1U);
    expect_named_after_none(lines);
}

// --- The opener's placement of a moved channel -------------------------------

// A HelperHost that always has a helper.
class Helpers final : public detail::HelperHost {
public:
    [[nodiscard]] bool give_to_helper(
        std::size_t /*index*/, HalChannelState& /*state*/) noexcept override {
        ++given;
        return true;
    }
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): read by the tests
    std::size_t given = 0;
};

// A channel moved in an earlier generation is placed on a helper at every
// open, WHY `moved`, whatever the placement answers (an explicit
// `every_cycle` included), and is not movable again (D-410, Q2's fourth
// condition).
// The opener's guard (D-411): a channel placed by `auto` on the scan thread
// is movable only if it serves no output; one that serves an output is
// kept, so that its held rule is a refusal.
// tree(`outputs`) opened by `auto` on the scan thread: the slot's movable
// and kept are each other's opposite, by the output (D-411).
void expect_kept_by_outputs(bool outputs) {
    TestLines lines;
    const TestHal hal{lines};
    HalCompiled compiled = compile_with(hal, tree(outputs));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    EXPECT_EQ(serves_outputs(compiled.config.channels.at(0)), outputs);
    const StepClock clock;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    lines.placement.reason = PlacementReason::AUTO_PLATFORM;
    ASSERT_EQ(opener.poll(clock.monotonic_ns()), NEVER_NS);
    EXPECT_FALSE(opener.slot(0).on_helper());
    EXPECT_EQ(opener.slot(0).movable(), !outputs) << outputs;
    EXPECT_EQ(opener.slot(0).kept(), outputs) << outputs;
}

TEST(ScanMoveOpenerTest, AChannelThatServesAnOutputIsKeptNotMovable) {
    expect_kept_by_outputs(true);
    expect_kept_by_outputs(false);
}

TEST(ScanMoveOpenerTest, AMovedChannelIsPlacedOnAHelperWhateverThePlacement) {
    TestLines lines;
    const TestHal hal{lines};
    HalCompiled compiled = compile_with(hal, tree(false));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    StepClock clock;
    Lines logged;
    Result<Logger> logger = Logger::create(std::make_unique<LinesSink>(logged),
                                           {.component = "unit-test"});
    ASSERT_TRUE(logger.ok());
    Result<std::shared_ptr<LogQueue>> queue = logger.value().make_queue(8);
    ASSERT_TRUE(queue.ok());
    Helpers helpers;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    opener.set_log(queue.value());
    opener.set_helper_host(&helpers);
    opener.mark_moved(0);
    lines.placement.reason = PlacementReason::SCAN_EXPLICIT;
    ASSERT_EQ(opener.poll(clock.monotonic_ns()), NEVER_NS);
    EXPECT_EQ(helpers.given, 1U);
    EXPECT_TRUE(opener.slot(0).on_helper());
    EXPECT_FALSE(opener.slot(0).movable());
    // Opened again, by `auto` this time: still a helper's, not movable.
    lines.placement.reason = PlacementReason::AUTO_PLATFORM;
    opener.slot(0).give_back();
    (void)opener.poll(clock.monotonic_ns());
    clock.advance(compiled.config.channels.at(0).connection.reconnect_max_ns);
    (void)opener.poll(clock.monotonic_ns());
    EXPECT_EQ(helpers.given, 2U);
    EXPECT_TRUE(opener.slot(0).on_helper());
    EXPECT_FALSE(opener.slot(0).movable());
    ASSERT_TRUE(logger.value().flush(WAIT).ok());
    EXPECT_EQ(count_with(logged.snapshot(),
                         "MESSAGE_ID=io-channel-placement|CHANNEL=c1|"
                         "PLACEMENT=helper|WHY=moved|"),
              2U);
}

// How often `io-outputs-bus-may-stall` is logged, with `bus` for its BUS, for
// tree(`outputs`) opened twice and placed as `placed`.
std::size_t bus_warnings(bool outputs, const HalPlacement& placed,
                         std::string_view bus) {
    TestLines lines;
    const TestHal hal{lines};
    HalCompiled compiled = compile_with(hal, tree(outputs));
    StepClock clock;
    Lines logged;
    Result<Logger> logger = Logger::create(std::make_unique<LinesSink>(logged),
                                           {.component = "unit-test"});
    Result<std::shared_ptr<LogQueue>> queue = logger.value().make_queue(16);
    Helpers helpers;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    opener.set_log(queue.value());
    opener.set_helper_host(&helpers);
    lines.placement = placed;
    (void)opener.poll(clock.monotonic_ns());
    opener.slot(0).give_back();
    (void)opener.poll(clock.monotonic_ns());
    clock.advance(compiled.config.channels.at(0).connection.reconnect_max_ns);
    (void)opener.poll(clock.monotonic_ns());
    (void)logger.value().flush(WAIT);
    const std::vector<std::string> all = logged.snapshot();
    EXPECT_EQ(count_with(all, "MESSAGE_ID=io-channel-placement"), 2U);
    const std::size_t warned =
        count_with(all, "MESSAGE_ID=io-outputs-bus-may-stall");
    EXPECT_EQ(count_with(all, std::string("MESSAGE_ID=io-outputs-bus-may-stall|"
                                          "CHANNEL=c1|BUS=")
                                  .append(bus)),
              warned);
    return warned;
}

// A channel with outputs on the scan thread, its chip off the platform bus
// or on one nobody could read (an explicit `every_cycle`; D-411): one
// WARNING with the bus, not another at the reopen. None on the platform bus,
// on no bus (the simulator), for a channel of inputs, or on a helper.
TEST(ScanBusOpenerTest, OutputsOffThePlatformBusAreWarnedOfOnce) {
    HalPlacement placed{
        .helper = false,
        .call_bound_ns = scada::driver::test::TEST_CALL_BOUND_NS,
        .reason = PlacementReason::SCAN_EXPLICIT,
        .bus = PlacementBus::I2C};
    EXPECT_EQ(bus_warnings(true, placed, "i2c"), 1U);
    EXPECT_EQ(bus_warnings(false, placed, "i2c"), 0U);
    placed.bus = PlacementBus::UNKNOWN;
    EXPECT_EQ(bus_warnings(true, placed, "unknown"), 1U);
    placed.bus = PlacementBus::PLATFORM;
    EXPECT_EQ(bus_warnings(true, placed, "platform"), 0U);
    placed.bus = PlacementBus::NONE;
    EXPECT_EQ(bus_warnings(true, placed, "none"), 0U);
    placed.bus = PlacementBus::SPI;
    placed.helper = true;
    EXPECT_EQ(bus_warnings(true, placed, "spi"), 0U);
}

// A hand-over (a reload or a generation change that reconfigures the
// channel, D-404) asks the placement again: a channel moved before stays on
// a helper, WHY `moved`, though the placement now says the scan thread by
// the platform bus, and is not movable again (D-410: the move lasts until
// the process restarts; SCADA's condition on PR 656).
TEST(ScanMoveOpenerTest, AMovedChannelStaysOnAHelperAcrossAHandOver) {
    TestLines lines;
    const TestHal hal{lines};
    HalCompiled compiled = compile_with(hal, tree(false));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const StepClock clock;
    Lines logged;
    Result<Logger> logger = Logger::create(std::make_unique<LinesSink>(logged),
                                           {.component = "unit-test"});
    ASSERT_TRUE(logger.ok());
    Result<std::shared_ptr<LogQueue>> queue = logger.value().make_queue(8);
    ASSERT_TRUE(queue.ok());
    Helpers helpers;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    opener.set_log(queue.value());
    opener.set_helper_host(&helpers);
    opener.mark_moved(0);
    lines.placement.helper = false;
    lines.placement.reason = PlacementReason::AUTO_PLATFORM;
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
              HalStatus::OK);
    EXPECT_EQ(opener.adopt_handed(0, std::move(state)), nullptr);
    EXPECT_EQ(helpers.given, 1U);
    EXPECT_TRUE(opener.slot(0).on_helper());
    EXPECT_FALSE(opener.slot(0).movable());
    ASSERT_TRUE(logger.value().flush(WAIT).ok());
    EXPECT_EQ(count_with(logged.snapshot(),
                         "MESSAGE_ID=io-channel-placement|CHANNEL=c1|"
                         "PLACEMENT=helper|WHY=moved|"),
              1U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
