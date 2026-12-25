// The open of a local channel and its hand-over to the scan thread (driver
// interface contract 13.5, "a channel open_channel could not open"; #287
// slice 287-d1, D-254): the main thread's retries and their log, the tags
// and orders of a channel not open, the scan thread's take-over, and the
// fail-safe write still due after it.

#include "channel_opener.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "hal_fixture.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "scada/test/scheduling.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "scan_worker.h"
#include "sim_transport.h"
#include "tag_writer.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sched.h>
#include <sys/eventfd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
using detail::FailSafeState;
using detail::OpenStatus;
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
constexpr std::uint32_t BUTTON = 0;  // d1's points
constexpr std::uint32_t LAMP = 1;
constexpr std::uint32_t LAMP_LINE = 5;
constexpr std::size_t CAPACITY = 8;
constexpr std::chrono::seconds WAIT{30};

// The local defaults of 8.13.1, the lamp's `at_start` as given.
std::string tree(std::string_view at_start = "hold") {
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: " +
               std::string(at_start) + " } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: safe, after: 0s }, "
           "on_generation_change: hold }\n";
}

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

class ScanOpenTest : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, tree());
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
        opener_ =
            std::make_unique<ChannelOpener>(hal_, config_.channels, clock_);
        opener_->set_log(queue.value());
    }

    void build() {
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &opener_->slot(0),
                        .tags = &tags_,
                        .link = &link_,
                        .host = &host_}};
        auto made = ScanEngine::create(hal_, channels, clock_,
                                       detail::FailSafeSettings{.grace_ns = 0});
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    // Each retry after a failed open comes at twice the last back-off, up
    // to `max_ns`; `now` ends at the last retry.
    void expect_doubling(std::int64_t& now, std::int64_t min_ns,
                         std::int64_t max_ns) {
        std::uint32_t opens = lines_hal_.opens;
        std::int64_t backoff = min_ns;
        while (backoff < max_ns) {
            now += backoff;
            backoff = std::min(max_ns, backoff * 2);
            EXPECT_EQ(opener_->poll(now), now + backoff);
            EXPECT_EQ(lines_hal_.opens, ++opens);
        }
    }

    std::vector<std::string> lines() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return lines_.snapshot();
    }

    [[nodiscard]] Order lamp_order() {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = LAMP;
        made.output = 0;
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
    std::unique_ptr<ChannelOpener> opener_;
    std::unique_ptr<ScanEngine> engine_;
    std::uint64_t tickets_ = 0;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// --- The main thread's retries ---------------------------------------------

TEST_F(ScanOpenTest, AFailedOpenIsRetriedAtTheBackOffDoublingToTheMaximum) {
    const std::int64_t min_ns = config_.channels[0].connection.reconnect_min_ns;
    const std::int64_t max_ns = config_.channels[0].connection.reconnect_max_ns;
    ASSERT_GT(max_ns, 2 * min_ns);
    lines_hal_.failing_open = true;
    std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now), now + min_ns);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::FAILED);
    EXPECT_EQ(opener_->poll(now + min_ns - 1), now + min_ns);  // not due
    EXPECT_EQ(lines_hal_.opens, 1U);
    expect_doubling(now, min_ns, max_ns);
    now += max_ns;
    EXPECT_EQ(opener_->poll(now), now + max_ns);  // stays at the maximum
    // One record for the change to failed, none for the retries.
    EXPECT_EQ(count_with(lines(), "STATE=failed"), 1U);
}

// A backend that answers FAILED with its state set breaks 13.5's strong
// guarantee: the opener releases the lines all the same, so that no line
// descriptor leaks, and keeps nothing (the systems review of PR 360).
TEST_F(ScanOpenTest, AStateSetWithAFailedOpenIsClosedAndNotKept) {
    lines_hal_.failing_open_with_state = true;
    const std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::FAILED);
    EXPECT_EQ(opener_->slot(0).state(), nullptr);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].requested);
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);  // nothing kept to close again
}

TEST_F(ScanOpenTest,
       AnAbsentDeviceIsRetriedAtTheMaximumAndLoggedOncePerChange) {
    const std::int64_t max_ns = config_.channels[0].connection.reconnect_max_ns;
    lines_hal_.absent = true;
    std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now), now + max_ns);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::ABSENT);
    now += max_ns;
    EXPECT_EQ(opener_->poll(now), now + max_ns);
    lines_hal_.absent = false;  // plugged back in
    now += max_ns;
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
    EXPECT_NE(opener_->slot(0).state(), nullptr);
    const std::vector<std::string> logged = lines();
    EXPECT_EQ(count_with(logged, "MESSAGE_ID=io-channel-open"), 2U);
    EXPECT_EQ(count_with(logged, "STATE=absent"), 1U);
    EXPECT_EQ(count_with(logged, "STATE=open|WAS=absent"), 1U);
}

// 12: a disabled channel is never connected. The opener asks for no retry
// and logs nothing about it.
TEST_F(ScanOpenTest, ADisabledChannelIsNeverOpened) {
    config_.channels.at(0).enabled = false;
    std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    now += 100 * config_.channels.at(0).connection.reconnect_max_ns;
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(lines_hal_.opens, 0U);
    EXPECT_EQ(opener_->slot(0).state(), nullptr);
    EXPECT_EQ(count_with(lines(), "CHANNEL="), 0U);
}

// Nor taken over by the scan, should an open state ever reach its slot.
TEST_F(ScanOpenTest, ADisabledChannelNeverTakesAStateOver) {
    (void)opener_->poll(clock_.monotonic_ns());
    ASSERT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
    config_.channels.at(0).enabled = false;
    build();
    engine_->scan();
    EXPECT_FALSE(opener_->slot(0).adopted());
    EXPECT_EQ(engine_->counts(0).reads, 0U);
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::DISABLED);
    config_.channels.at(0).enabled = true;  // closed as it was opened
}

// The taken-over channel publishes its disabled device DISABLED too, and its
// lines are not requested: an output among them would be driven at the open.
TEST_F(ScanOpenTest, ADisabledDeviceStaysDisabledAtTheTakeOver) {
    config_.channels.at(0).devices.at(0).enabled = false;
    build();
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::DISABLED);
    (void)opener_->poll(clock_.monotonic_ns());
    ASSERT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
    engine_->scan();
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::DISABLED);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].requested);
    EXPECT_EQ(tags_.point(0, BUTTON).writes, 0);
}

// Until the running configuration is recorded nothing is opened, and the
// open is not put off by it (13.4, D-354).
TEST_F(ScanOpenTest, AskedNotToOpenItOpensNothingUntilTheNextPoll) {
    const std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now, false), NEVER_NS);
    EXPECT_EQ(lines_hal_.opens, 0U);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::NOT_TRIED);
    EXPECT_EQ(opener_->poll(now), NEVER_NS);  // open: no retry to come
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
}

TEST_F(ScanOpenTest, AStoppedOpenerOpensNothing) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    opener_->stop();
    lines_hal_.failing_open = false;
    EXPECT_EQ(opener_->poll(clock_.monotonic_ns() + 60 * SECOND_NS), NEVER_NS);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(opener_->slot(0).state(), nullptr);
}

// --- A channel not open
// --------------------------------------------------------

TEST_F(ScanOpenTest, ANotOpenChannelsPointsAreBadCommFailOncePerChange) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    engine_->scan();
    for (const std::uint32_t point : {BUTTON, LAMP}) {
        const RecordingTags::Written written = tags_.point(0, point);
        EXPECT_EQ(written.quality, tag::Quality::BAD);
        EXPECT_TRUE(tags_.has_flag(0, point, tag::QualityFlag::COMM_FAIL));
        EXPECT_EQ(written.writes, 1);  // not again at the second scan
    }
    EXPECT_EQ(engine_->counts(0).reads, 0U);
}

TEST_F(ScanOpenTest, AnAbsentChannelsPointsAreAbsentWithoutCommFail) {
    lines_hal_.absent = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    for (const std::uint32_t point : {BUTTON, LAMP}) {
        EXPECT_EQ(tags_.point(0, point).quality, tag::Quality::BAD);
        EXPECT_FALSE(tags_.has_flag(0, point, tag::QualityFlag::COMM_FAIL));
    }
}

// Check 8 does not list CONNECTING: the order reaches the scan thread and
// is refused there, as check 11 refuses a remote one, COMM_FAIL with
// nothing sent (the SCADA review of the 287-d plan, A-3; D-254).
TEST_F(ScanOpenTest, AnOrderToANotOpenChannelIsRefusedCommFailNothingSent) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::CONNECTING);
    Order order = lamp_order();
    ASSERT_TRUE(link_.admit(order));
    engine_->scan();
    const std::vector<detail::Outcome> answered = outcomes();
    ASSERT_EQ(answered.size(), 1U);
    EXPECT_EQ(answered[0].status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(answered[0].reason,
              static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(answered[0].sent);
    EXPECT_EQ(lines_hal_.write_calls, 0U);
}

// --- The take-over
// ----------------------------------------------------------------

TEST_F(ScanOpenTest, AStateHandedOverIsTakenOverAtTheNextCycle) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    lines_hal_.failing_open = false;
    clock_.advance(SECOND_NS);
    EXPECT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    EXPECT_FALSE(opener_->slot(0).adopted());
    engine_->scan();
    EXPECT_TRUE(opener_->slot(0).adopted());
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::RUNNING);
    EXPECT_EQ(engine_->counts(0).reads, 1U);
    EXPECT_EQ(tags_.point(0, BUTTON).quality, tag::Quality::GOOD);
}

// A fail-safe write due while the channel could not be opened stays
// PENDING (13.5); it goes out in the cycle that takes the state over,
// after at_start, without waiting for its retry.
TEST_F(ScanOpenTest, AFailSafeWriteStillDueGoesOutAtTheTakeOver) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    host_.set(true, ControlRead::UP);
    engine_->scan();
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    engine_->scan();
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::PENDING);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    lines_hal_.failing_open = false;
    clock_.advance(1);
    // The retry is due later on the main thread's clock than the scan's.
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns() + 60 * SECOND_NS), NEVER_NS);
    lines_hal_.lines[LAMP_LINE].level = true;  // as at_start: hold found it
    engine_->scan();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(engine_->fail_safe_state(0), FailSafeState::APPLIED);
}

TEST_F(ScanOpenTest, CloseAllClosesEachOpenedChannelOnce) {
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    engine_->scan();
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

TEST_F(ScanOpenTest, CloseAllCountsAStateTheScanThreadNeverTookOver) {
    (void)opener_->poll(clock_.monotonic_ns());
    EXPECT_EQ(opener_->close_all(), 1U);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

// The hand-over under ThreadSanitizer: the main thread retries and hands
// the state over while the scan thread runs its cycles.
TEST_F(ScanOpenTest, TheHandOverWhileTheScanThreadRuns) {
    lines_hal_.failing_open = true;
    (void)opener_->poll(clock_.monotonic_ns());
    build();
    detail::ScanWorker worker(*engine_, 100'000, 0);
    ASSERT_TRUE(worker.start().ok());
    lines_hal_.failing_open = false;
    // The open in the main thread, while the scan thread runs.
    EXPECT_EQ(opener_->poll(clock_.monotonic_ns() + SECOND_NS), NEVER_NS);
    const auto deadline = std::chrono::steady_clock::now() + WAIT;
    while (!opener_->slot(0).adopted() &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_TRUE(opener_->slot(0).adopted());
    worker.request_stop();
    worker.join();
    EXPECT_GT(engine_->counts(0).reads, 0U);
    EXPECT_EQ(opener_->close_all(), 0U);
}

// --- The scan thread's refused writes (107-c1b1, D-305) -------------------

// The scan thread's refused tag writes reach the count the main thread
// reads as a worker's (`refused_writes`, logged as driver-writes-refused):
// its sinks' counts are summed after each cycle, by the worker's cycle
// hook. A context of none refuses every write (SCADA_E_INVALID), so the
// first BAD written to the channel not open is refused.
TEST(ScanThreadCounts, ARefusedTagWriteReachesTheMainThreadsCount) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled =
        compile_with(hal, test::one_device("          - { name: button, "
                                           "address: { line: 3, direction: "
                                           "input } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    StepClock clock;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    detail::ScanThread thread(nullptr, std::nullopt, clock, &scada_tag_write,
                              hal, 1'000'000);
    ASSERT_TRUE(thread.start().ok());
    thread.assign(compiled.config.channels, opener, 0, nullptr);
    std::vector<detail::ScanBegin> begins(1);
    detail::PointHandles& points = begins.front().points;
    points.first = {0};
    points.handles.push_back(1);  // any handle: the context refuses it
    points.bit_first.push_back(0);
    points.panel_first = {0};
    thread.begin(std::move(begins));
    const auto deadline = std::chrono::steady_clock::now() + WAIT;
    while (thread.refused_writes() == 0 && !thread.returned() &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_GT(thread.refused_writes(), 0U);
    EXPECT_FALSE(thread.returned()) << thread.failure().message();
    thread.request_stop();
    const auto stopped_by = std::chrono::steady_clock::now() + WAIT;
    while (!thread.returned() &&
           std::chrono::steady_clock::now() < stopped_by) {
        std::this_thread::yield();
    }
    EXPECT_TRUE(thread.join_if_returned());
}

// A re-time of the scan thread (D-323): one asked for before the scan
// runs is its first period; one asked for while it runs is taken at a
// cycle boundary; the stall limit follows. ScanRunner::retime refuses a
// period of 0 or less.
constexpr std::int64_t MILLI_NS = 1'000'000;

// Waits until `done` holds, the thread has returned, or WAIT passes;
// whether `done` held.
template <typename Done>
[[nodiscard]] bool scan_waits_for(const detail::ScanThread& thread, Done done) {
    const auto deadline = std::chrono::steady_clock::now() + WAIT;
    while (!done() && !thread.returned() &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    return done();
}

// Gives `thread` its one channel and a handle, so that it runs.
void begin_one_channel(detail::ScanThread& thread, const CompiledConfig& config,
                       ChannelOpener& opener) {
    thread.assign(config.channels, opener, 0, nullptr);
    std::vector<detail::ScanBegin> begins(1);
    detail::PointHandles& points = begins.front().points;
    points.first = {0};
    points.handles.push_back(1);
    points.bit_first.push_back(0);
    points.panel_first = {0};
    thread.begin(std::move(begins));
}

// Stops `thread` and joins it once it has returned.
void stop_and_join(detail::ScanThread& thread) {
    thread.request_stop();
    (void)scan_waits_for(thread, [&] { return thread.returned(); });
    EXPECT_TRUE(thread.join_if_returned());
}

// The wake after every cycle (DI 2.5, D-331): a stub in place of
// scada_tag_notify_wake counts its calls and refuses every third. The
// thread calls it once after each cycle, cycles that wrote nothing
// included, with its context, and counts the refusals apart from the
// refused writes.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the stub's counter, reached from a function pointer
std::atomic<std::uint64_t> stub_wakes{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

int counting_wake(scada_ctx* /*ctx*/) {
    const std::uint64_t calls = stub_wakes.fetch_add(1) + 1;
    return calls % 3 == 0 ? SCADA_E_IO : SCADA_OK;
}

TEST(ScanThreadWake, TheScanWakesOnceAfterEveryCycle) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled =
        compile_with(hal, test::one_device("          - { name: button, "
                                           "address: { line: 3, direction: "
                                           "input } }\n"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    StepClock clock;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    stub_wakes.store(0);
    detail::ScanThread thread(nullptr, std::nullopt, clock, &scada_tag_write,
                              hal, MILLI_NS, &counting_wake);
    ASSERT_TRUE(thread.start().ok());
    begin_one_channel(thread, compiled.config, opener);
    EXPECT_TRUE(scan_waits_for(thread, [&] { return thread.wakes() >= 30; }));
    stop_and_join(thread);
    // One wake per cycle: the thread's count is the stub's, and the
    // progress (the waits before the first cycle, then the cycles) is at
    // least as large.
    EXPECT_EQ(thread.wakes(), stub_wakes.load());
    EXPECT_GE(thread.progress(), thread.wakes());
    EXPECT_EQ(thread.refused_wakes(), thread.wakes() / 3);
}

// D-349: the scan thread is created under the normal scheduler whatever
// its creator's, then asks for SCHED_FIFO itself: it runs under that when
// granted, else under the normal one (13.1's fallback mode), never under
// its creator's. SCHED_BATCH stands for a creator's real-time policy; a
// stub in place of scada_tag_notify_wake records the policy after each
// cycle, on the scan thread.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the stub's record, reached from a function pointer
std::atomic<int> scan_policy{-1};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

int policy_wake(scada_ctx* /*ctx*/) {
    scan_policy.store(::sched_getscheduler(0));
    return SCADA_OK;
}

// Runs a scan thread started from a SCHED_BATCH creator with `priority`
// until it has scanned: how it was created, and the policy it ran under.
std::pair<ThreadPolicy, int> scan_policy_at(int priority) {
    TestLines lines;
    const TestHal hal(lines);
    HalCompiled compiled =
        compile_with(hal, test::one_device("          - { name: button, "
                                           "address: { line: 3, direction: "
                                           "input } }\n"));
    EXPECT_TRUE(compiled.status.ok()) << compiled.errors;
    StepClock clock;
    ChannelOpener opener(hal, compiled.config.channels, clock);
    scan_policy.store(-1);
    detail::ScanThread thread(nullptr, std::nullopt, clock, &scada_tag_write,
                              hal, MILLI_NS, &policy_wake);
    bool started = false;
    EXPECT_TRUE(scada::test::run_under(SCHED_BATCH,
                                       [&] { started = thread.start().ok(); }));
    if (!started) {
        return {thread.policy(), -1};
    }
    thread.assign(compiled.config.channels, opener, priority, nullptr);
    std::vector<detail::ScanBegin> begins(1);
    detail::PointHandles& points = begins.front().points;
    points.first = {0};
    points.handles.push_back(1);
    points.bit_first.push_back(0);
    points.panel_first = {0};
    thread.begin(std::move(begins));
    EXPECT_TRUE(scan_waits_for(thread, [] { return scan_policy.load() >= 0; }));
    stop_and_join(thread);
    return {thread.policy(), scan_policy.load()};
}

TEST(ScanThreadPolicy, WithoutAPriorityItRunsUnderTheNormalScheduler) {
    const auto [created, ran] = scan_policy_at(0);
    EXPECT_EQ(created, ThreadPolicy::NORMAL);
    EXPECT_EQ(ran, SCHED_OTHER);
}

TEST(ScanThreadPolicy, WithAPriorityItRunsUnderFifoOrTheNormalScheduler) {
    constexpr int PRIORITY = 95;
    const auto [created, ran] = scan_policy_at(PRIORITY);
    EXPECT_EQ(created, ThreadPolicy::NORMAL);
    // Granted where the process may take SCHED_FIFO (root, or RLIMIT_RTPRIO),
    // refused with EPERM elsewhere: either way not SCHED_BATCH.
    EXPECT_EQ(ran,
              scada::test::fifo_allowed(PRIORITY) ? SCHED_FIFO : SCHED_OTHER);
}

// One input channel of the test HAL and a scan thread over it, scanning at
// `period_ns` once begun.
class RetimeRig {
public:
    explicit RetimeRig(std::int64_t period_ns)
        : compiled_(compile_with(
              hal_, test::one_device("          - { name: button, "
                                     "address: { line: 3, direction: "
                                     "input } }\n"))),
          opener_(hal_, compiled_.config.channels, clock_),
          thread_(nullptr, std::nullopt, clock_, &scada_tag_write, hal_,
                  period_ns) {}
    // Starts the thread and gives it its channel: it builds and runs.
    [[nodiscard]] bool run() {
        if (!compiled_.status.ok() || !thread_.start().ok()) {
            return false;
        }
        begin_one_channel(thread_, compiled_.config, opener_);
        return true;
    }
    [[nodiscard]] bool limit_is(std::int64_t period_ns) const {
        return thread_.stall_limit_ns() ==
               detail::scan_stall_limit_ns(period_ns);
    }
    [[nodiscard]] detail::ScanThread& thread() { return thread_; }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    HalCompiled compiled_;
    StepClock clock_;
    ChannelOpener opener_;
    detail::ScanThread thread_;
};

TEST(ScanThreadRetime, TheStallLimitFollowsTheScanPeriod) {
    RetimeRig rig(MILLI_NS);
    EXPECT_TRUE(rig.limit_is(MILLI_NS));
    EXPECT_EQ(detail::ScanRunner::retime(rig.thread(), 0).code(),
              StatusCode::INVALID_ARGUMENT);
    // Asked for before the scan runs: taken at its first cycle boundary.
    ASSERT_TRUE(detail::ScanRunner::retime(rig.thread(), 5 * MILLI_NS).ok());
    EXPECT_TRUE(rig.limit_is(MILLI_NS));
    ASSERT_TRUE(rig.run());
    EXPECT_TRUE(scan_waits_for(rig.thread(),
                               [&] { return rig.limit_is(5 * MILLI_NS); }));
    ASSERT_TRUE(detail::ScanRunner::retime(rig.thread(), MILLI_NS).ok());
    EXPECT_TRUE(
        scan_waits_for(rig.thread(), [&] { return rig.limit_is(MILLI_NS); }));
    EXPECT_FALSE(rig.thread().returned()) << rig.thread().failure().message();
    stop_and_join(rig.thread());
}

// The scan thread held once its worker is built, before the worker is
// published: what the hold sees and when it is released.
class BuiltHold {
public:
    static void hold(void* context) {
        auto& self = *static_cast<BuiltHold*>(context);
        std::unique_lock lock(self.mutex_);
        self.held_ = true;
        self.changed_.notify_all();
        (void)self.changed_.wait_for(lock, WAIT,
                                     [&] { return self.released_; });
    }
    [[nodiscard]] bool wait_held() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, WAIT, [&] { return held_; });
    }
    void release() {
        const std::lock_guard lock(mutex_);
        released_ = true;
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool held_ = false;
    bool released_ = false;
};

// A period asked for while the worker is built and not yet published (the
// C++ review of PR 495): the thread's ScanPeriod is the worker's one
// source, so that period is the one the scan takes, never lost to one read
// before it.
TEST(ScanThreadRetime, APeriodAskedForWhileTheWorkerIsBuiltIsTaken) {
    RetimeRig rig(MILLI_NS);
    BuiltHold hold;
    rig.thread().set_built_hold(&BuiltHold::hold, &hold);
    ASSERT_TRUE(rig.run());
    ASSERT_TRUE(hold.wait_held());
    ASSERT_TRUE(detail::ScanRunner::retime(rig.thread(), 7 * MILLI_NS).ok());
    hold.release();
    EXPECT_TRUE(scan_waits_for(rig.thread(),
                               [&] { return rig.limit_is(7 * MILLI_NS); }));
    const std::uint64_t taken = rig.thread().progress();
    EXPECT_TRUE(scan_waits_for(
        rig.thread(), [&] { return rig.thread().progress() >= taken + 3; }));
    EXPECT_TRUE(rig.limit_is(7 * MILLI_NS));
    stop_and_join(rig.thread());
}

// 100 ms to 10 ms at the thread (the C++ review of PR 495): until the scan
// has run a full cycle at 10 ms, the limit is 3 × 100 ms + 1 s, never the
// period merely asked for. The re-time is asked for just after a boundary,
// so two more cannot pass before the limit is read unless the test thread
// is held up for over 110 ms; that case alone may read the new limit.
TEST(ScanThreadRetime, TheStraddlingCycleKeepsTheLongerLimitAtTheThread) {
    constexpr std::int64_t SLOW_NS = 100 * MILLI_NS;
    constexpr std::int64_t FAST_NS = 10 * MILLI_NS;
    RetimeRig rig(SLOW_NS);
    ASSERT_TRUE(rig.run());
    const std::uint64_t begun = rig.thread().progress();
    ASSERT_TRUE(scan_waits_for(
        rig.thread(), [&] { return rig.thread().progress() > begun + 1; }));
    const std::uint64_t before = rig.thread().progress();
    ASSERT_TRUE(detail::ScanRunner::retime(rig.thread(), FAST_NS).ok());
    const bool slow_limit = rig.limit_is(SLOW_NS);
    const std::uint64_t after = rig.thread().progress();
    EXPECT_TRUE(slow_limit || after >= before + 2)
        << "progress " << before << " to " << after;
    EXPECT_TRUE(
        scan_waits_for(rig.thread(), [&] { return rig.limit_is(FAST_NS); }));
    stop_and_join(rig.thread());
}

// --- at_start (13.4; conformance test 38's framework rows) ----------------

// Opens the lamp's channel of tree(at_start) with the line found at
// `level`, as an input until now.
TestLines::Line open_with(std::string_view at_start, bool level,
                          bool holds = false) {
    TestLines lines;
    lines.holds_outputs = holds;
    const TestHal hal(lines);
    HalCompiled compiled = compile_with(hal, tree(at_start));
    EXPECT_TRUE(compiled.status.ok()) << compiled.errors;
    lines.lines[LAMP_LINE].output = false;
    lines.lines[LAMP_LINE].level = level;
    std::unique_ptr<HalChannelState> state;
    EXPECT_EQ(hal.open_channel(compiled.config.channels.at(0), state),
              HalStatus::OK);
    return lines.lines[LAMP_LINE];
}

TEST(ScanAtStart, HoldKeepsTheLevelFoundAndDrivesIt) {
    for (const bool level : {false, true}) {
        const TestLines::Line line = open_with("hold", level);
        EXPECT_TRUE(line.output);
        EXPECT_TRUE(line.requested);
        EXPECT_EQ(line.level, level);
        EXPECT_EQ(line.safe_writes + line.writes, 0U);
    }
}

TEST(ScanAtStart, SafeRequestsTheLineAtItsSafeState) {
    for (const bool level : {false, true}) {
        const TestLines::Line line = open_with("safe", level);
        EXPECT_TRUE(line.output);
        EXPECT_FALSE(line.level);  // safe_state: off
    }
}

// A held output (W1) is never written: no `at_start` level either.
TEST(ScanAtStart, AHeldOutputIsGivenNoLevel) {
    const TestLines::Line line = open_with("safe", true, true);
    EXPECT_TRUE(line.level);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
