// The open of a local channel and its hand-over to the scan thread (driver
// interface contract 13.5, "a channel open_channel could not open"; #287
// slice 287-d1, D-254): the main thread's retries and their log, the tags
// and orders of a channel not open, the scan thread's take-over, and the
// fail-safe write still due after it.

#include "channel_end.h"
#include "channel_opener.h"
#include "channel_thread.h"
#include "command_link.h"
#include "compile_fixture.h"
#include "fail_safe.h"
#include "hal_fixture.h"
#include "log_limit.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "scada/test/scheduling.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "scan_worker.h"
#include "sim_transport.h"
#include "system_tags.h"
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
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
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
using detail::TakeOver;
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
        // The level first, as "L3|" for an ERROR (log.h's numbers).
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

// Each of `parts` is in exactly one of `lines`.
::testing::AssertionResult each_once(
    const std::vector<std::string>& lines,
    std::initializer_list<std::string_view> parts) {
    for (const std::string_view part : parts) {
        if (const std::size_t found = count_with(lines, part); found != 1) {
            return ::testing::AssertionFailure()
                   << part << " in " << found << " records";
        }
    }
    return ::testing::AssertionSuccess();
}

class ScanOpenTest : public ::testing::Test {
protected:
    // The tree the test compiles: d1 with an input and an output.
    [[nodiscard]] virtual std::string source() const { return tree(); }

    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, source());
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

    void build() { build(tags_); }

    // The engine with `tags` as the channel's tag sink.
    void build(TagSink& tags) {
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .slot = &opener_->slot(0),
                        .tags = &tags,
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

    // A READ_NOW of d1's `button`, as the command core queues it.
    [[nodiscard]] Order button_read() {
        Order made{};
        made.ticket = ++tickets_;
        made.device = 0;
        made.point = BUTTON;
        made.output = detail::NO_OUTPUT;
        made.epoch = link_.device(0).epoch();
        made.request.operation = SCADA_OP_READ_NOW;
        made.request.expiry_mono_ns = clock_.monotonic_ns() + 10 * SECOND_NS;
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

    // The lamp's target after a HANDED take-over whose seed is `shown`
    // (D-404); its line written nothing.
    RecordingTags::Written handed_with(detail::OutputSeed::Shown shown) {
        build();
        std::unique_ptr<HalChannelState> state;
        EXPECT_EQ(
            hal_.open_channel(config_.channels[0], OpenKind::START, state),
            HalStatus::OK);
        detail::OutputSeed seed;
        seed.state.value = bool_value(true);  // the value before the limit
        seed.state.quality = tag::Quality::UNCERTAIN;
        seed.shown = shown;
        opener_->seed(OutputAt{.channel = 0, .device = 0, .output = 0}, seed);
        EXPECT_EQ(opener_->adopt_handed(0, std::move(state)), nullptr);
        engine_->scan();
        EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
        return tags_.point(0, LAMP);
    }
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

// A channel its configuration asks what the unit cannot serve (REFUSED,
// #675): retried at the maximum, as ABSENT, with one ERROR naming the
// remedy and none at the retries; opened once the cause is gone. Its points
// read as a FAILED open's: BAD COMM_FAIL.
TEST_F(ScanOpenTest, ARefusedOpenIsRetriedAtTheMaximumAndLoggedOnce) {
    const std::int64_t max_ns = config_.channels[0].connection.reconnect_max_ns;
    lines_hal_.refused = true;
    std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now), now + max_ns);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::REFUSED);
    build();
    engine_->scan();
    EXPECT_TRUE(tags_.has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
    EXPECT_EQ(opener_->poll(now + max_ns - 1), now + max_ns);  // not due
    now += max_ns;
    EXPECT_EQ(opener_->poll(now), now + max_ns);  // not the minimum
    EXPECT_EQ(lines_hal_.opens, 2U);
    lines_hal_.refused = false;  // the unit was fixed
    now += max_ns;
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
    const std::vector<std::string> logged = lines();
    EXPECT_EQ(count_with(logged, "MESSAGE_ID=io-channel-open"), 2U);
    EXPECT_EQ(count_with(logged,
                         "L3|local channel refused by its configuration on "
                         "this unit"),
              1U);
    EXPECT_EQ(count_with(logged, "then commit or restart scada-io"), 1U);
    EXPECT_EQ(count_with(logged, "STATE=refused|WAS=not_tried"), 1U);
    EXPECT_EQ(count_with(logged, "STATE=open|WAS=refused"), 1U);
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

// --- A channel whose device went away (#525 a, DI 13.5, D-346) ---------------

// d1 with one input and no output: a channel GONE ends and opens again.
class ScanGoneTest : public ScanOpenTest {
protected:
    // The largest back-off at 1 s, so that several ends and returns fit in
    // one period of the records' limit (10 s).
    void SetUp() override {
        ScanOpenTest::SetUp();
        config_.channels.at(0).connection.reconnect_max_ns = SECOND_NS;
    }

    [[nodiscard]] std::string source() const override {
        return test::one_device(
            "          - { name: button, address: { line: 3, direction: "
            "input } }\n");
    }

    // Opened, taken over and read once; then `gone`, and one more scan,
    // which ends the channel and hands it back.
    void open_then_gone() {
        ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
        build();
        lines_hal_.lines[3].level = true;
        engine_->scan();
        ASSERT_EQ(tags_.point(0, BUTTON).quality, tag::Quality::GOOD);
        lines_hal_.gone.store(true);
        engine_->scan();
    }

    [[nodiscard]] std::int64_t max_ns() const {
        return config_.channels[0].connection.reconnect_max_ns;
    }
    [[nodiscard]] std::int64_t min_ns() const {
        return config_.channels[0].connection.reconnect_min_ns;
    }

    // `times` retries of the main thread from `now`, the chip still away:
    // each one due only at the maximum back-off, and an open each.
    ::testing::AssertionResult retries_at_the_maximum(std::int64_t& now,
                                                      int times) {
        for (int retry = 0; retry < times; ++retry) {
            const std::int64_t due = now + max_ns();
            if (opener_->poll(due - 1) != due) {
                return ::testing::AssertionFailure() << "due early";
            }
            now = due;
            if (opener_->poll(now) != now + max_ns()) {
                return ::testing::AssertionFailure() << "not at the maximum";
            }
        }
        return ::testing::AssertionSuccess();
    }

    // One end and one return within the records' period: taken over and
    // read, ended, taken back at `now`, and opened again a back-off later.
    ::testing::AssertionResult end_and_return(std::int64_t& now) {
        engine_->scan();
        lines_hal_.gone.store(true);
        engine_->scan();
        (void)opener_->poll(now);
        now += max_ns();
        if (opener_->poll(now) != NEVER_NS) {
            return ::testing::AssertionFailure() << "not opened again";
        }
        return ::testing::AssertionSuccess();
    }

    // `done` ends and reopens of `times`, each end closed once, by the main
    // thread, after the scan's last read of it.
    ::testing::AssertionResult each_end_closed_once(std::uint32_t done,
                                                    std::uint32_t times) {
        if (done != times) {
            return ::testing::AssertionFailure() << done << " of " << times;
        }
        if (lines_hal_.closes != engine_->counts(0).gone) {
            return ::testing::AssertionFailure()
                   << lines_hal_.closes << " closes, "
                   << engine_->counts(0).gone << " ends";
        }
        if (lines_hal_.reads_on_closed.load() != 0) {
            return ::testing::AssertionFailure() << "a read on a closed state";
        }
        return ::testing::AssertionSuccess();
    }

    // Waits, at most until `deadline`, for `done` to hold.
    static bool waits_for(const std::function<bool()>& done,
                          std::chrono::steady_clock::time_point deadline) {
        while (!done()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }

    // With the scan thread running: the state taken over, then ended and
    // given back, taken back at `now` and opened again a back-off later.
    bool end_and_reopen_on_thread(
        std::int64_t& now, std::chrono::steady_clock::time_point deadline) {
        detail::ChannelSlot& slot = opener_->slot(0);
        if (!waits_for([&slot] { return slot.adopted(); }, deadline)) {
            return false;
        }
        lines_hal_.gone.store(true);
        if (!waits_for([&slot] { return slot.status() == OpenStatus::GONE; },
                       deadline)) {
            return false;
        }
        (void)opener_->poll(now);  // taken back and closed
        now += max_ns();
        return opener_->poll(now) == NEVER_NS;
    }
};

TEST_F(ScanGoneTest, AGoneReadEndsTheChannelAndHandsItsStateBack) {
    open_then_gone();
    const std::uint64_t epoch = link_.device(0).epoch();
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->counts(0).read_failures, 0U);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::GONE);
    EXPECT_EQ(opener_->slot(0).state(), nullptr);
    // CONNECTING, not DEMOTED (the committee's ruling on #525).
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::CONNECTING);
    ASSERT_FALSE(tags_.states().empty());
    EXPECT_EQ(tags_.states().back().second, DeviceStatus::CONNECTING);
    // 5.2's ABSENT: BAD without COMM_FAIL, counted in points_absent; the
    // channel's state 0 (11.1).
    EXPECT_EQ(tags_.point(0, BUTTON).quality, tag::Quality::BAD);
    EXPECT_FALSE(tags_.has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
    const detail::LocalChannel* const local = engine_->local(0);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->link, ChannelLink::DISCONNECTED);
    EXPECT_EQ(local->devices.at(0).points_absent, 1U);
    // No HAL call from now on, and nothing rewritten while it is away.
    const int writes = tags_.point(0, BUTTON).writes;
    engine_->scan();
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).reads, 2U);
    EXPECT_EQ(tags_.point(0, BUTTON).writes, writes);
    EXPECT_EQ(link_.device(0).epoch(), epoch);
    EXPECT_EQ(lines_hal_.reads_on_closed.load(), 0U);
}

// A new epoch at the end: an order checked before it is refused at its
// execution, never written to a state the main thread may close (D-344).
TEST_F(ScanGoneTest, TheEndMovesTheDevicesEpoch) {
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    build();
    engine_->scan();
    const std::uint64_t running = link_.device(0).epoch();
    lines_hal_.gone.store(true);
    engine_->scan();
    EXPECT_NE(link_.device(0).epoch(), running);
}

TEST_F(ScanGoneTest, TheMainThreadClosesItOnceAndRetriesAsAbsentAtTheMaximum) {
    open_then_gone();
    lines_hal_.absent = true;  // the chip is still away
    std::int64_t now = clock_.monotonic_ns();
    // Taken back: closed once, no set_safe_state, the retry at the maximum.
    EXPECT_EQ(opener_->poll(now), now + max_ns());
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::ABSENT);
    EXPECT_FALSE(opener_->slot(0).adopted());
    // The retries: at the maximum each, never the doubling back-off.
    EXPECT_TRUE(retries_at_the_maximum(now, 3));
    EXPECT_EQ(lines_hal_.opens, 4U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    // The scan shows the retries as it showed the end: nothing rewritten.
    const int writes = tags_.point(0, BUTTON).writes;
    engine_->scan();
    EXPECT_EQ(tags_.point(0, BUTTON).writes, writes);
    // One record of the end, at WARNING, and none of the ABSENT retries.
    const std::vector<std::string> logged = lines();
    EXPECT_EQ(count_with(logged, "STATE=gone|WAS=open|EPISODES=1"), 1U);
    EXPECT_EQ(count_with(logged, "STATE=absent"), 0U);
}

// While nothing may be opened (the configuration is not recorded, 13.4) a
// state given back is taken back all the same; only the reopen waits.
TEST_F(ScanGoneTest, IsTakenBackThoughNothingMayBeOpened) {
    open_then_gone();
    const std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now, false), NEVER_NS);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::ABSENT);
    EXPECT_EQ(opener_->poll(now + max_ns(), false), NEVER_NS);
    EXPECT_EQ(lines_hal_.opens, 1U);
    EXPECT_EQ(opener_->poll(now + max_ns()), NEVER_NS);  // open again
    EXPECT_EQ(lines_hal_.opens, 2U);
}

TEST_F(ScanGoneTest, TheDeviceBackIsOpenedTakenOverAndReadAgain) {
    open_then_gone();
    lines_hal_.absent = true;
    std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    lines_hal_.absent = false;  // the chip is back
    now += max_ns();
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::OPEN);
    lines_hal_.lines[3].level = false;
    engine_->scan();
    EXPECT_TRUE(opener_->slot(0).adopted());
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::RUNNING);
    const detail::LocalChannel* const local = engine_->local(0);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(local->link, ChannelLink::CONNECTED);
    EXPECT_EQ(local->connects, 2U);
    EXPECT_EQ(local->devices.at(0).points_absent, 0U);
    const RecordingTags::Written button = tags_.point(0, BUTTON);
    EXPECT_EQ(button.quality, tag::Quality::GOOD);
    EXPECT_EQ(button.value, 0);
    EXPECT_EQ(engine_->counts(0).reads, 3U);
    EXPECT_EQ(lines_hal_.reads_on_closed.load(), 0U);
    EXPECT_EQ(count_with(lines(), "STATE=open|WAS=gone|EPISODES=1"), 1U);
    // Stopped later: the state of the reopen is closed once.
    opener_->stop();
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 2U);
}

// The reopen's first read decides the points: until it they stay as the
// end left them (ABSENT); a FAILED one writes them COMM_FAIL as any.
TEST_F(ScanGoneTest, TheReopensFirstReadDecidesThePoints) {
    open_then_gone();
    std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    now += max_ns();
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    lines_hal_.failing_reads = 1;
    engine_->scan();
    EXPECT_EQ(tags_.point(0, BUTTON).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
    // The input state started again at the reopen (9.1): no value read
    // since, so NOT_INIT, not the 1 read before the end.
    EXPECT_TRUE(tags_.has_flag(0, BUTTON, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(tags_.point(0, BUTTON).value, 0);
    lines_hal_.lines[3].level = true;
    engine_->scan();
    EXPECT_EQ(tags_.point(0, BUTTON).quality, tag::Quality::GOOD);
    EXPECT_EQ(tags_.point(0, BUTTON).value, 1);
}

// Two chips with the label: the reopen answers FAILED and is retried at the
// channel's back-off, from its minimum; it is logged as a change.
TEST_F(ScanGoneTest, AReopenThatFailsIsRetriedAtTheBackOff) {
    // The back-off at its maximum before the end: failed opens first, so
    // that only the take-back's reset brings it to the minimum again.
    config_.channels.at(0).connection.reconnect_max_ns = 8 * min_ns();
    lines_hal_.failing_open = true;
    std::int64_t now = clock_.monotonic_ns();
    ASSERT_EQ(opener_->poll(now), now + min_ns());
    expect_doubling(now, min_ns(), max_ns());
    lines_hal_.failing_open = false;
    now += max_ns();
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    build();
    engine_->scan();
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    (void)opener_->poll(now);
    lines_hal_.failing_open = true;
    now += max_ns();
    EXPECT_EQ(opener_->poll(now), now + min_ns());
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::FAILED);
    // The scan shows FAILED as for an open that failed: COMM_FAIL.
    engine_->scan();
    EXPECT_TRUE(tags_.has_flag(0, BUTTON, tag::QualityFlag::COMM_FAIL));
    lines_hal_.failing_open = false;
    now += min_ns();
    EXPECT_EQ(opener_->poll(now), NEVER_NS);
    const std::vector<std::string> logged = lines();
    EXPECT_EQ(count_with(logged, "STATE=failed|WAS=gone"), 1U);
    EXPECT_EQ(count_with(logged, "STATE=open|WAS=failed|EPISODES=1"), 1U);
}

// The stop with a state given back and not yet taken back: closed once.
TEST_F(ScanGoneTest, AStopWhileGoneClosesTheStateOnce) {
    open_then_gone();
    opener_->stop();
    EXPECT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

TEST_F(ScanGoneTest, AStopAfterTheTakeBackClosesNothingMore) {
    open_then_gone();
    (void)opener_->poll(clock_.monotonic_ns());
    opener_->stop();
    EXPECT_EQ(opener_->close_all(), 0U);
    EXPECT_EQ(lines_hal_.closes, 1U);
}

// Ends and returns within the period: the first of each at once, the rest
// in one summary of each per 10 s, with their count (D-344's limit).
TEST_F(ScanGoneTest, EndsAndReturnsAreLimitedPerChannel) {
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    build();
    std::int64_t now = clock_.monotonic_ns();
    for (int time = 0; time < 5; ++time) {
        ASSERT_TRUE(end_and_return(now));
    }
    ASSERT_LT(now - clock_.monotonic_ns(), detail::LOG_LIMIT_PERIOD_NS);
    EXPECT_TRUE(
        each_once(lines(), {"STATE=gone|WAS=open|EPISODES=1",
                            "STATE=open|WAS=gone|EPISODES=1", "STATE=gone"}));
    // Each kind's period runs from its first record: both are due here.
    (void)opener_->poll(now + detail::LOG_LIMIT_PERIOD_NS);
    EXPECT_TRUE(
        each_once(lines(), {"STATE=gone|EPISODES=4", "STATE=open|EPISODES=4"}));
}

// The three orders at a GONE (#525 a; 8.14, 13.5): each answered once.

// A READ_NOW taken in the cycle whose read is GONE: no read reached the
// device, so TIMEOUT NO_RESPONSE, and nothing more after the end.
TEST_F(ScanGoneTest, AReadNowHeldWhenTheChannelGoesTimesOutOnce) {
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    build();
    engine_->scan();
    Order read = button_read();
    ASSERT_TRUE(link_.admit(read));
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_EQ(taken.front().ticket, read.ticket);
    EXPECT_EQ(taken.front().status, SCADA_RESULT_TIMEOUT);
    EXPECT_EQ(taken.front().reason,
              static_cast<std::uint16_t>(Reason::NO_RESPONSE));
    EXPECT_FALSE(taken.front().sent);
    EXPECT_EQ(link_.in_flight(), 0U);
    engine_->scan();
    EXPECT_TRUE(outcomes().empty());
}

// Check 11 at the scan: a READ_NOW to a channel that is gone is REJECTED
// COMM_FAIL with no HAL call, as to a channel never opened.
TEST_F(ScanGoneTest, AReadNowToAGoneChannelIsRefusedCommFail) {
    open_then_gone();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    const std::uint64_t reads = engine_->counts(0).reads;
    Order read = button_read();
    ASSERT_TRUE(link_.admit(read));
    engine_->scan();
    const std::vector<detail::Outcome> taken = outcomes();
    ASSERT_EQ(taken.size(), 1U);
    EXPECT_EQ(taken.front().ticket, read.ticket);
    EXPECT_EQ(taken.front().status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(taken.front().reason,
              static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(taken.front().sent);
    EXPECT_EQ(engine_->counts(0).reads, reads);
    EXPECT_EQ(lines_hal_.reads_on_closed.load(), 0U);
}

// --- A channel with outputs that goes away (#525's second part, D-351) ----

// Takes the outcomes as the scan posts them, with the device's state at
// that moment, so that a test sees the state a requester would find.
class OutcomeWatch final : public TagSink {
public:
    struct Seen {
        detail::Outcome outcome;
        DeviceStatus state = DeviceStatus::CONNECTING;
    };

    explicit OutcomeWatch(OrderLink& link) : link_(&link) {}
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {}
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus state) noexcept override {
        demoted_ = demoted_ || state == DeviceStatus::DEMOTED;
    }
    SCADA_RT void delivery_ends() noexcept override { take(); }

    // The outcome of `ticket`; an empty one if none was seen.
    [[nodiscard]] Seen of(std::uint64_t ticket) {
        take();
        const auto found = std::find_if(
            seen_.begin(), seen_.end(),
            [ticket](const Seen& one) { return one.outcome.ticket == ticket; });
        return found != seen_.end() ? *found : Seen{};
    }

    // A DEMOTED was published at some point.
    [[nodiscard]] bool demoted() const noexcept { return demoted_; }

    // Every outcome so far, those posted outside a delivery included.
    [[nodiscard]] const std::vector<Seen>& seen() {
        take();
        return seen_;
    }

private:
    void take() noexcept {
        detail::Outcome outcome{};
        while (link_->take_outcome(outcome)) {
            seen_.push_back(
                Seen{.outcome = outcome, .state = link_->device(0).state()});
        }
    }

    OrderLink* link_;
    std::vector<Seen> seen_;
    bool demoted_ = false;
};

// The fail-safe journal taken so far.
std::vector<detail::FailSafeRecord> journal(ScanEngine& engine) {
    std::vector<detail::FailSafeRecord> taken;
    detail::FailSafeRecord record{};
    while (engine.take_fail_safe_record(record)) {
        taken.push_back(record);
    }
    return taken;
}

std::size_t count_of(const std::vector<detail::FailSafeRecord>& records,
                     detail::FailSafeEvent event) {
    return static_cast<std::size_t>(
        std::count_if(records.begin(), records.end(),
                      [event](const detail::FailSafeRecord& record) {
                          return record.event == event;
                      }));
}

// The records of row `row` and `event`.
std::size_t count_of(const std::vector<detail::FailSafeRecord>& records,
                     std::uint32_t row, detail::FailSafeEvent event) {
    return static_cast<std::size_t>(
        std::count_if(records.begin(), records.end(),
                      [row, event](const detail::FailSafeRecord& record) {
                          return record.row == row && record.event == event;
                      }));
}

// `records` has one REOPEN record of row `row`, `from` to `after`.
::testing::AssertionResult one_reopen(
    const std::vector<detail::FailSafeRecord>& records, std::uint32_t row,
    FailSafeState from, FailSafeState after) {
    if (const std::size_t found =
            count_of(records, row, detail::FailSafeEvent::REOPEN);
        found != 1) {
        return ::testing::AssertionFailure() << found << " reopen records";
    }
    const auto record =
        std::find_if(records.begin(), records.end(),
                     [row](const detail::FailSafeRecord& each) {
                         return each.row == row &&
                                each.event == detail::FailSafeEvent::REOPEN;
                     });
    if (record->from != from || record->to != after) {
        return ::testing::AssertionFailure()
               << "from " << static_cast<int>(record->from) << " to "
               << static_cast<int>(record->to);
    }
    return ::testing::AssertionSuccess();
}

// Forwards to the test's RecordingTags and, each time device 0 is written
// RUNNING, calls `at_running`: a test sees what was settled when a
// requester could first see the device RUNNING. Single-threaded.
class RunningWatch final : public TagSink {
public:
    explicit RunningWatch(RecordingTags& tags) : tags_(&tags) {}
    SCADA_RT void write_point(std::uint32_t device, std::uint32_t point,
                              const ProcessedSample& sample) noexcept override {
        tags_->write_point(device, point, sample);
    }
    SCADA_RT void device_state(std::uint32_t device,
                               DeviceStatus state) noexcept override {
        tags_->device_state(device, state);
        if (device == 0 && state == DeviceStatus::RUNNING && at_running_) {
            at_running_();
        }
    }
    SCADA_RT void fail_safe_state(std::uint32_t device, std::uint32_t output,
                                  std::int64_t state) noexcept override {
        tags_->fail_safe_state(device, output, state);
    }
    SCADA_RT void delivery_begins() noexcept override {
        tags_->delivery_begins();
    }
    SCADA_RT void delivery_ends() noexcept override { tags_->delivery_ends(); }
    SCADA_RT void sample_begins(std::uint32_t device, std::uint32_t point,
                                std::size_t text_bytes) noexcept override {
        tags_->sample_begins(device, point, text_bytes);
    }
    void channel_link(ChannelLink link) noexcept override {
        tags_->channel_link(link);
    }

    // The hook called at each RUNNING of device 0.
    void on_running(std::function<void()> hook) {
        at_running_ = std::move(hook);
    }

private:
    RecordingTags* tags_;
    std::function<void()> at_running_;
};

// What a test reads at RUNNING: the lamp's target, its row and its count.
struct AtRunning {
    tag::Quality quality = tag::Quality::BAD;
    std::uint16_t flags = 0;
    std::int64_t value = -1;
    FailSafeState row = FailSafeState::NONE;
    std::uint64_t reopens = 0;
};

// d1 with the button, the lamp, and a horn on line 6, both outputs safe at
// a control loss; the largest back-off at 1 s.
class ScanGoneOutputTest : public ScanOpenTest {
protected:
    static constexpr std::uint32_t HORN = 2;
    static constexpr std::uint32_t HORN_LINE = 6;
    static constexpr std::uint32_t LAMP_ROW = 0;  // the outputs' order
    static constexpr std::uint32_t HORN_ROW = 1;
    static constexpr std::uint32_t REFUSE_ALL = 1000;
    static constexpr int MAX_CYCLES = 20;

    void SetUp() override {
        ScanOpenTest::SetUp();
        config_.channels.at(0).connection.reconnect_max_ns = SECOND_NS;
    }

    [[nodiscard]] std::string source() const override {
        return test::one_device(
                   "          - { name: button, address: { line: 3, "
                   "direction: input } }\n"
                   "          - { name: lamp, access: rw, storage: volatile, "
                   "address: { line: 5, direction: output, at_start: hold } "
                   "}\n"
                   "          - { name: horn, access: rw, storage: volatile, "
                   "address: { line: 6, direction: output, at_start: hold } "
                   "}\n") +
               "outputs:\n"
               "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
               "on_control_loss: { action: safe, after: 0s }, "
               "on_generation_change: hold }\n"
               "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
               "target: d1.horn, no_feedback: true, on_shutdown: safe, "
               "on_control_loss: { action: safe, after: 0s }, "
               "on_generation_change: hold }\n";
    }

    // Opened and taken over; with `tags` as the sink.
    void open(TagSink& tags) {
        ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
        build(tags);
        engine_->scan();
        ASSERT_EQ(link_.device(0).state(), DeviceStatus::RUNNING);
    }

    // Control lost on both outputs, written safe and APPLIED.
    void applied() {
        host_.set(true, ControlRead::UP);
        engine_->scan();
        host_.set(true, ControlRead::DOWN);
        clock_.advance(1);
        engine_->scan();
        ASSERT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::APPLIED);
        ASSERT_EQ(engine_->fail_safe_state(HORN_ROW), FailSafeState::APPLIED);
        ASSERT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    }

    // 5.2's ABSENT: BAD, without COMM_FAIL.
    [[nodiscard]] bool absent(std::uint32_t point) const {
        return tags_.point(0, point).quality == tag::Quality::BAD &&
               !tags_.has_flag(0, point, tag::QualityFlag::COMM_FAIL);
    }

    // Control lost, every safe write refused until the lamp's row is
    // FAILED.
    void fail_rows() {
        host_.set(true, ControlRead::UP);
        engine_->scan();
        host_.set(true, ControlRead::DOWN);
        lines_hal_.refusing_writes = REFUSE_ALL;
        for (int cycle = 0; cycle < MAX_CYCLES && !lamp_failed(); ++cycle) {
            clock_.advance(detail::FAILSAFE_MAX_INTERVAL_NS);
            engine_->scan();
        }
        lines_hal_.refusing_writes = 0;
    }
    [[nodiscard]] bool lamp_failed() const {
        return engine_->fail_safe_state(LAMP_ROW) == FailSafeState::FAILED;
    }

    [[nodiscard]] Order horn_order() {
        Order made = lamp_order();
        made.point = HORN;
        made.output = 1;
        return made;
    }

    [[nodiscard]] std::int64_t max_ns() const {
        return config_.channels[0].connection.reconnect_max_ns;
    }

    // Control lost before the channel is open: both rows PENDING, nothing
    // written, as when the engine of a new generation starts (D-355).
    void pending_before_the_open() {
        build(tags_);
        host_.set(true, ControlRead::UP);
        engine_->scan();
        host_.set(true, ControlRead::DOWN);
        clock_.advance(1);
        engine_->scan();
        ASSERT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
        (void)journal(*engine_);
    }

    // The first open, a REOPEN as the opener was told or found, taken over:
    // the lamp's row APPLIED by the open, with its `reopen` record, and
    // nothing written (D-351).
    void the_reopen_is_the_rows_write() {
        lines_hal_.lines[LAMP_LINE].level = true;  // found high
        ASSERT_EQ(opener_->poll(clock_.monotonic_ns() + max_ns()), NEVER_NS);
        EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
        EXPECT_EQ(opener_->slot(0).take_over(), TakeOver::REOPEN);
        EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);  // at its safe value
        the_take_over_is_the_rows_write();
    }

    // The scan's take-over of that open: the row APPLIED with its `reopen`
    // record, the lamp not written again.
    void the_take_over_is_the_rows_write() {
        engine_->scan();
        EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::APPLIED);
        EXPECT_TRUE(one_reopen(journal(*engine_), LAMP_ROW,
                               FailSafeState::PENDING, FailSafeState::APPLIED));
        EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
        EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    }

    // The main thread takes the gone state back and, at the maximum
    // back-off, opens it again.
    void reopen() {
        std::int64_t now = clock_.monotonic_ns();
        ASSERT_EQ(opener_->poll(now), now + max_ns());
        now += max_ns();
        // The lines came back high, as a device's default may be; the
        // open then requests them as its kind says.
        lines_hal_.lines[LAMP_LINE].level = true;
        lines_hal_.lines[HORN_LINE].level = true;
        ASSERT_EQ(opener_->poll(now), NEVER_NS);
    }
};

// A GONE read ends a channel with outputs too: its devices CONNECTING, the
// state handed back, and the main thread closes it with no set_safe_state
// (the device cannot be written) and retries it as ABSENT.
TEST_F(ScanGoneOutputTest, AGoneReadEndsAChannelWithOutputs) {
    open(tags_);
    const std::uint32_t safe_call = lines_hal_.last_safe_call;
    lines_hal_.gone.store(true);
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->counts(0).read_failures, 0U);
    EXPECT_EQ(link_.device(0).state(), DeviceStatus::CONNECTING);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::GONE);
    const std::int64_t now = clock_.monotonic_ns();
    EXPECT_EQ(opener_->poll(now), now + max_ns());
    EXPECT_EQ(lines_hal_.closes, 1U);
    EXPECT_EQ(lines_hal_.last_safe_call, safe_call);
    EXPECT_EQ(opener_->slot(0).status(), OpenStatus::ABSENT);
    const std::uint64_t reads = engine_->counts(0).reads;
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).reads, reads);
    EXPECT_EQ(lines_hal_.calls_after_close, 0U);
}

// The level last written to a line is not known once its device went away
// (D-351, D-355), nor when the write before the failing one was OK: a reopen
// after a generation change then holds the line as it is found.
TEST_F(ScanGoneOutputTest, AGoneChannelForgetsTheLevelsWritten) {
    const OutputAt horn{.channel = 0, .device = 0, .output = 1};
    open(tags_);
    Order before = horn_order();
    ASSERT_TRUE(link_.admit(before));
    engine_->scan();
    ASSERT_TRUE(engine_->last_written(horn).has_value());
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_FALSE(engine_->last_written(horn).has_value());
}

// A write_outputs that answers GONE ends the channel in that call: no read
// follows, and its order is answered once, REJECTED COMM_FAIL with nothing
// sent, by a device already CONNECTING. An order checked before is refused
// at its execution, with no HAL call.
TEST_F(ScanGoneOutputTest, AGoneWriteEndsTheChannelBeforeItsOrderIsAnswered) {
    OutcomeWatch watch(link_);
    open(watch);
    // One write answered OK first: its result must not be read again.
    Order before = horn_order();
    ASSERT_TRUE(link_.admit(before));
    engine_->scan();
    ASSERT_EQ(watch.seen().size(), 1U);
    ASSERT_EQ(watch.seen().front().outcome.status, SCADA_RESULT_OK);
    Order written = lamp_order();
    const Order held = lamp_order();  // checked while the device ran
    ASSERT_TRUE(link_.admit(written));
    const std::uint32_t write_calls = lines_hal_.write_calls;
    const std::uint64_t reads = engine_->counts(0).reads;
    lines_hal_.gone.store(true);
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(lines_hal_.write_calls, write_calls + 1);
    EXPECT_EQ(engine_->counts(0).reads, reads);
    ASSERT_EQ(watch.seen().size(), 2U);
    const OutcomeWatch::Seen first = watch.seen().back();
    EXPECT_EQ(first.outcome.ticket, written.ticket);
    EXPECT_EQ(first.outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(first.outcome.reason,
              static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(first.outcome.sent);
    EXPECT_EQ(first.state, DeviceStatus::CONNECTING);
    // Ended, not demoted first (D-344's rule is for a FAILED call).
    EXPECT_FALSE(watch.demoted());
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
    Order late = held;
    ASSERT_TRUE(link_.admit(late));
    engine_->scan();
    ASSERT_EQ(watch.seen().size(), 3U);
    const detail::Outcome second = watch.seen().back().outcome;
    EXPECT_EQ(second.ticket, held.ticket);
    EXPECT_EQ(second.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(second.reason, static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(second.sent);
    EXPECT_EQ(lines_hal_.write_calls, write_calls + 1);
    engine_->scan();
    EXPECT_EQ(watch.seen().size(), 3U);
}

// A set_safe_state that answers GONE ends the channel in that call: the
// row stays PENDING, and an order of the same cycle on the other output
// is not written but answered, by a device already CONNECTING.
TEST_F(ScanGoneOutputTest,
       AGoneSafeWriteEndsTheChannelAndItsCyclesOrderIsNotWritten) {
    OutcomeWatch watch(link_);
    open(watch);
    host_.set(true, ControlRead::UP);
    engine_->scan();
    Order horn = horn_order();
    ASSERT_TRUE(link_.admit(horn));
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    const std::uint32_t safe_call = lines_hal_.last_safe_call;
    const std::uint32_t write_calls = lines_hal_.write_calls;
    const std::uint64_t reads = engine_->counts(0).reads;
    lines_hal_.gone.store(true);
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_NE(lines_hal_.last_safe_call, safe_call);  // the call that went
    EXPECT_EQ(lines_hal_.write_calls, write_calls);
    EXPECT_EQ(engine_->counts(0).reads, reads);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
    ASSERT_EQ(watch.seen().size(), 1U);
    const OutcomeWatch::Seen answered = watch.seen().front();
    EXPECT_EQ(answered.outcome.ticket, horn.ticket);
    EXPECT_EQ(answered.outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(answered.outcome.reason,
              static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(answered.outcome.sent);
    EXPECT_EQ(answered.state, DeviceStatus::CONNECTING);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].writes, 0U);
    engine_->scan();
    EXPECT_EQ(watch.seen().size(), 1U);
}

// A write withheld because the channel is gone is no call (D-355): the
// device's counters show the safe write that answered GONE, and no more.
TEST_F(ScanGoneOutputTest, AWithheldWriteIsNotCounted) {
    open(tags_);
    host_.set(true, ControlRead::UP);
    engine_->scan();
    const detail::LocalChannel* const local = engine_->local(0);
    ASSERT_NE(local, nullptr);
    const DeviceCounts& counts = local->devices.at(0).counts;
    const std::uint64_t requests = counts.requests;
    const std::uint64_t errors = counts.errors;
    const std::uint32_t write_calls = lines_hal_.write_calls;
    Order horn = horn_order();
    ASSERT_TRUE(link_.admit(horn));
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    ASSERT_EQ(lines_hal_.write_calls, write_calls);
    EXPECT_EQ(counts.requests, requests + 1);
    EXPECT_EQ(counts.errors, errors + 1);
}

// A chip that goes in the middle of a write_outputs (the committee on
// #525, D-351): the write of the line request that went keeps its OK, and
// its order is answered OK; the one that failed and those after it are
// NOT_WRITTEN, their orders REJECTED COMM_FAIL with nothing sent.
TEST_F(ScanGoneOutputTest, AGoneMidWriteKeepsTheResultsOfTheWritesBefore) {
    OutcomeWatch watch(link_);
    open(watch);
    Order lamp = lamp_order();
    Order horn = horn_order();
    ASSERT_TRUE(link_.admit(lamp));
    ASSERT_TRUE(link_.admit(horn));
    lines_hal_.gone_at_write = 1;
    engine_->scan();
    EXPECT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 1U);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].writes, 0U);
    ASSERT_EQ(watch.seen().size(), 2U);
    const OutcomeWatch::Seen went = watch.of(lamp.ticket);
    EXPECT_EQ(went.outcome.status, SCADA_RESULT_OK);
    EXPECT_TRUE(went.outcome.sent);
    EXPECT_EQ(went.state, DeviceStatus::CONNECTING);
    const OutcomeWatch::Seen failed = watch.of(horn.ticket);
    EXPECT_EQ(failed.outcome.status, SCADA_RESULT_REJECTED);
    EXPECT_EQ(failed.outcome.reason,
              static_cast<std::uint16_t>(Reason::COMM_FAIL));
    EXPECT_FALSE(failed.outcome.sent);
    EXPECT_EQ(failed.state, DeviceStatus::CONNECTING);
}

// The same in a set_safe_state: the row whose write went is APPLIED and
// then, the channel gone, PENDING with its level not known; the other row
// was never written and stays PENDING with no record.
TEST_F(ScanGoneOutputTest, AGoneMidSafeWriteKeepsTheRowThatWent) {
    open(tags_);
    host_.set(true, ControlRead::UP);
    engine_->scan();
    (void)journal(*engine_);
    lines_hal_.lines[LAMP_LINE].level = true;
    lines_hal_.lines[HORN_LINE].level = true;
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    lines_hal_.gone_at_write = 1;
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 0U);
    EXPECT_TRUE(lines_hal_.lines[HORN_LINE].level);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
    EXPECT_EQ(engine_->fail_safe_state(HORN_ROW), FailSafeState::PENDING);
    EXPECT_EQ(count_of(journal(*engine_), detail::FailSafeEvent::LEVEL_UNKNOWN),
              1U);
}

// A set_safe_state that answers GONE and sets no result (as the test HAL's
// whole-call GONE leaves them): the OK of the call before must not be read
// again (D-351, the C++ review of PR 578). The row, PENDING again for a new
// control loss, stays PENDING: never APPLIED, so no LEVEL_UNKNOWN either.
TEST_F(ScanGoneOutputTest, AGoneSafeWriteDoesNotReadTheLastCallsOk) {
    open(tags_);
    applied();
    host_.set(true, ControlRead::UP);
    clock_.advance(1);
    engine_->scan();
    ASSERT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::NONE);
    (void)journal(*engine_);
    host_.set(true, ControlRead::DOWN);
    clock_.advance(1);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    EXPECT_EQ(count_of(records, detail::FailSafeEvent::LEVEL_UNKNOWN), 0U);
    EXPECT_TRUE(std::none_of(records.begin(), records.end(),
                             [](const detail::FailSafeRecord& record) {
                                 return record.to == FailSafeState::APPLIED;
                             }));
}

// While gone, every point of the channel reads 5.2's ABSENT, its outputs'
// targets included: an OK write of the call that went is not shown over
// it (the committee on #525, D-351).
TEST_F(ScanGoneOutputTest, TheOutputsTagsAreAbsentWhileGone) {
    open(tags_);
    Order lamp = lamp_order();
    Order horn = horn_order();
    ASSERT_TRUE(link_.admit(lamp));
    ASSERT_TRUE(link_.admit(horn));
    lines_hal_.gone_at_write = 1;
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_TRUE(absent(BUTTON));
    EXPECT_TRUE(absent(LAMP));
    EXPECT_TRUE(absent(HORN));
    engine_->scan();
    EXPECT_TRUE(absent(LAMP));
}

// The committee's rule 1, then its point 2: each APPLIED row goes back to
// PENDING with one LEVEL_UNKNOWN record and nothing is sent while gone;
// the reopen requests both outputs at their safe value, which is the rows'
// write: APPLIED again with one REOPEN record each, and no second write.
TEST_F(ScanGoneOutputTest,
       AnAppliedRowIsPendingWhileGoneAndAppliedByTheReopen) {
    open(tags_);
    applied();
    (void)journal(*engine_);
    lines_hal_.gone.store(true);
    clock_.advance(1);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
    EXPECT_EQ(engine_->fail_safe_state(HORN_ROW), FailSafeState::PENDING);
    const std::vector<detail::FailSafeRecord> ended = journal(*engine_);
    EXPECT_EQ(ended.size(), 2U);
    EXPECT_EQ(count_of(ended, detail::FailSafeEvent::LEVEL_UNKNOWN), 2U);
    EXPECT_TRUE(std::all_of(ended.begin(), ended.end(),
                            [](const detail::FailSafeRecord& record) {
                                return record.from == FailSafeState::APPLIED &&
                                       record.to == FailSafeState::PENDING;
                            }));
    engine_->scan();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    reopen();
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);  // the open's safe level
    EXPECT_FALSE(lines_hal_.lines[HORN_LINE].level);
    engine_->scan();
    engine_->scan();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::APPLIED);
    EXPECT_EQ(engine_->fail_safe_state(HORN_ROW), FailSafeState::APPLIED);
    const std::vector<detail::FailSafeRecord> back = journal(*engine_);
    EXPECT_EQ(back.size(), 2U);
    EXPECT_EQ(count_of(back, detail::FailSafeEvent::REOPEN), 2U);
}

// The retries of a first open are START: only an open after a GONE is a
// REOPEN (13.5; D-351), and after one that succeeded the next GONE's
// reopens are REOPEN again.
TEST_F(ScanGoneOutputTest, OnlyTheOpensAfterAGoneAreReopens) {
    lines_hal_.failing_opens = 1;
    std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    now += config_.channels[0].connection.reconnect_min_ns;
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    build();
    engine_->scan();
    lines_hal_.gone.store(true);
    engine_->scan();
    reopen();
    EXPECT_EQ(lines_hal_.reopens, 1U);
    engine_->scan();
    lines_hal_.gone.store(true);
    engine_->scan();
    reopen();
    EXPECT_EQ(lines_hal_.reopens, 2U);
    EXPECT_EQ(lines_hal_.opens, 4U);
}

// D-355's LEVEL (the open after a generation change) whose open fails: the
// device may have gone and come back meanwhile, so the retry is a reopen,
// which never uses LEVEL (D-351, the SCADA check on PR 596): the lamp,
// whose level written last was on, is requested at its safe value, off.
TEST_F(ScanGoneOutputTest, AFailedOpenAtTheLevelWrittenLastIsRetriedAsAReopen) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::LEVEL;
    lamp.fail_safe.start_level = raw_bool(true);
    lines_hal_.absent = true;
    std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    lines_hal_.absent = false;
    lines_hal_.lines[LAMP_LINE].level = true;  // back, at its old level
    now += max_ns();
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
}

// A channel with no output at LEVEL whose first open fails is opened at
// START when it comes: only after a GONE or a failed LEVEL open is it a
// reopen.
TEST_F(ScanGoneOutputTest, AFailedFirstOpenWithoutALevelIsRetriedAtStart) {
    lines_hal_.absent = true;
    std::int64_t now = clock_.monotonic_ns();
    (void)opener_->poll(now);
    lines_hal_.absent = false;
    now += max_ns();
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    EXPECT_EQ(lines_hal_.reopens, 0U);
}

// The scan's take-over follows the open's kind as the opener handed it
// over, not the scan's own GONE (the SCADA review of PR 596): a failed
// open at LEVEL retried as a REOPEN applies the safe row and journals it.
TEST_F(ScanGoneOutputTest, ARetryAfterAFailedLevelOpenIsTakenOverAsAReopen) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::LEVEL;
    lamp.fail_safe.start_level = raw_bool(true);
    lines_hal_.absent = true;
    (void)opener_->poll(clock_.monotonic_ns());
    lines_hal_.absent = false;
    pending_before_the_open();
    the_reopen_is_the_rows_write();
}

// The same for a channel whose device went GONE while its lines were held
// across a generation change, marked by the main thread (D-351, D-355).
TEST_F(ScanGoneOutputTest, AChannelMarkedAReopenIsTakenOverAsOne) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::SAFE;  // as KeptLines hands it over
    opener_->reopen_next(0);
    pending_before_the_open();
    the_reopen_is_the_rows_write();
}

// A first open that is a START is taken over as one: no `reopen` record,
// the row still PENDING and written by the scan.
TEST_F(ScanGoneOutputTest, AStartIsNotTakenOverAsAReopen) {
    pending_before_the_open();
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    EXPECT_EQ(opener_->slot(0).take_over(), TakeOver::START);
    engine_->scan();
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    EXPECT_EQ(count_of(records, detail::FailSafeEvent::REOPEN), 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
}

// The first open holds an output whose `at_start` is hold; the reopen
// requests it at its safe value all the same (the committee on #525,
// D-351), and its target shows that write.
TEST_F(ScanGoneOutputTest, TheFirstOpenHoldsAndTheReopenIsSafe) {
    lines_hal_.lines[LAMP_LINE].level = true;
    open(tags_);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::START);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_EQ(lines_hal_.reopens, 1U);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);
    (void)journal(*engine_);
    engine_->scan();
    // In normal control, and each output's level set by the open: one
    // record each says why it moved (#640, D-399).
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    EXPECT_EQ(records.size(), 2U);
    EXPECT_TRUE(one_reopen(records, LAMP_ROW, FailSafeState::NONE,
                           FailSafeState::NONE));
    EXPECT_TRUE(one_reopen(records, HORN_ROW, FailSafeState::NONE,
                           FailSafeState::NONE));
    const RecordingTags::Written& lamp = tags_.point(0, LAMP);
    EXPECT_EQ(lamp.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    EXPECT_EQ(lamp.value, 0);
    // No condition holds: the rows claim nothing.
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::NONE);
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 0U);
}

// A FAILED row starts afresh at a reopen that succeeds (the committee on
// #525, Q3): PENDING, journalled, its refusals reset; the open at the safe
// value is then its write, APPLIED. A reopen that fails leaves it FAILED.
TEST_F(ScanGoneOutputTest, AFailedRowStartsAfreshAtASuccessfulReopen) {
    open(tags_);
    fail_rows();
    ASSERT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::FAILED);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::FAILED);
    (void)journal(*engine_);
    // A reopen that fails: still FAILED.
    std::int64_t now = clock_.monotonic_ns();
    ASSERT_EQ(opener_->poll(now), now + max_ns());
    lines_hal_.failing_opens = 1;
    now += max_ns();
    (void)opener_->poll(now);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    engine_->scan();
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::FAILED);
    // One that succeeds: a reopen too.
    now += max_ns();
    ASSERT_EQ(opener_->poll(now), NEVER_NS);
    EXPECT_EQ(lines_hal_.reopens, 2U);
    engine_->scan();
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::APPLIED);
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    // failed->pending, then pending->applied
    EXPECT_EQ(count_of(records, LAMP_ROW, detail::FailSafeEvent::STATE), 1U);
    EXPECT_EQ(count_of(records, LAMP_ROW, detail::FailSafeEvent::REOPEN), 1U);
}

// The order of the take-over (the C++ review of PR 596): the reopen's
// outputs are settled before the device is published RUNNING, so that a
// requester that sees RUNNING finds the safe target shown and its row
// APPLIED.
TEST_F(ScanGoneOutputTest, TheOutputsAreSettledBeforeTheDeviceIsRunning) {
    RunningWatch watch(tags_);
    AtRunning seen{};
    watch.on_running([this, &seen] {
        if (engine_ == nullptr) {
            return;
        }
        seen = AtRunning{.quality = tags_.point(0, LAMP).quality,
                         .flags = tags_.point(0, LAMP).flags,
                         .value = tags_.point(0, LAMP).value,
                         .row = engine_->fail_safe_state(LAMP_ROW)};
    });
    open(watch);
    applied();
    lines_hal_.gone.store(true);
    clock_.advance(1);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();
    seen = AtRunning{};
    engine_->scan();
    EXPECT_EQ(seen.quality, tag::Quality::UNCERTAIN);
    EXPECT_NE(seen.flags & static_cast<std::uint16_t>(SCADA_FLAG_LOCAL_TIME),
              0);
    EXPECT_EQ(seen.value, 0);  // safe_state: off
    EXPECT_EQ(seen.row, FailSafeState::APPLIED);
}

// The channel's end is taken before the reopen handed over just before it
// (ScanEngine::scan's order), so the rows end first: the open still set
// their lines and has its records, and the end's one write still goes
// (#640, D-399).
TEST_F(ScanGoneOutputTest, AReopenTakenOverAfterTheEndHasItsRecords) {
    open(tags_);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    (void)journal(*engine_);
    reopen();
    const detail::ChannelEnd every{.every = true, .gone = {}, .handovers = {}};
    engine_->request_channel_end(every);
    engine_->scan();
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    for (const std::uint32_t row : {LAMP_ROW, HORN_ROW}) {
        EXPECT_TRUE(one_reopen(records, row, FailSafeState::PENDING,
                               FailSafeState::PENDING));
        EXPECT_EQ(engine_->fail_safe_state(row), FailSafeState::APPLIED);
    }
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(lines_hal_.lines[HORN_LINE].safe_writes, 1U);
}

// d1 with the button and OUTPUTS outputs, safe at a control loss.
class ScanManyOutputsTest : public ScanGoneOutputTest {
protected:
    static constexpr std::uint32_t OUTPUTS = 50;
    static constexpr std::uint32_t FIRST_LINE = 10;

    [[nodiscard]] std::string source() const override {
        std::string points =
            "          - { name: button, address: { line: 3, direction: input "
            "} }\n";
        std::string outputs = "outputs:\n";
        for (std::uint32_t index = 0; index < OUTPUTS; ++index) {
            const std::string name = "o" + std::to_string(index);
            points.append("          - { name: ")
                .append(name)
                .append(", access: rw, storage: volatile, address: { line: ")
                .append(std::to_string(FIRST_LINE + index))
                .append(", direction: output, at_start: hold } }\n");
            outputs.append("  - { name: ")
                .append(name)
                .append("_cmd, area: a, safe_state: off, kind: single, ")
                .append("target: d1.")
                .append(name)
                .append(", no_feedback: true, on_shutdown: safe, ")
                .append("on_control_loss: { action: safe, after: 0s }, ")
                .append("on_generation_change: hold }\n");
        }
        return test::one_device(points) + outputs;
    }
};

// The most a cycle can journal: every output reopened, and its control lost
// in the same cycle, which makes four records a row. None is lost, though
// they pass the ring's least capacity (#640, D-399).
TEST_F(ScanManyOutputsTest, AReopenOfManyOutputsLosesNoRecord) {
    static_assert(OUTPUTS * detail::FAIL_SAFE_RECORDS_PER_ROW >
                  detail::FAIL_SAFE_JOURNAL_CAPACITY);
    open(tags_);
    host_.set(true, ControlRead::UP);
    engine_->scan();
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    (void)journal(*engine_);
    reopen();
    host_.set(true, ControlRead::DOWN);
    engine_->scan();
    EXPECT_EQ(engine_->safe_unjournalled(), 0U);
    const std::vector<detail::FailSafeRecord> records = journal(*engine_);
    EXPECT_EQ(records.size(), OUTPUTS * detail::FAIL_SAFE_RECORDS_PER_ROW);
    for (std::uint32_t row = 0; row < OUTPUTS; ++row) {
        EXPECT_TRUE(
            one_reopen(records, row, FailSafeState::NONE, FailSafeState::NONE))
            << "row " << row;
        EXPECT_EQ(engine_->fail_safe_state(row), FailSafeState::APPLIED);
    }
}

// A row that never wrote is left alone at the end: NONE claims nothing.
TEST_F(ScanGoneOutputTest, ARowWithNoConditionIsLeftAlone) {
    open(tags_);
    (void)journal(*engine_);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::NONE);
    EXPECT_TRUE(journal(*engine_).empty());
}

// The orderly stop does not wait for a gone channel: its rows PENDING are
// journalled NOT_APPLIED and left to the stop step (13.4; D-254).
TEST_F(ScanGoneOutputTest, AStopWhileGoneLeavesTheRowsToTheStopStep) {
    open(tags_);
    applied();
    lines_hal_.gone.store(true);
    clock_.advance(1);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    engine_->request_fail_safe_shutdown();
    engine_->scan();
    ASSERT_GT(engine_->stop_cycles(), 0U);
    EXPECT_TRUE(engine_->stop_settled());
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 1U);
    EXPECT_EQ(engine_->journal_not_applied(clock_.monotonic_ns()), 2U);
}

// A channel ended by a reload while it is gone: its one end write cannot
// go, so the rows stay PENDING (not FAILED: nothing was attempted) and are
// journalled NOT_APPLIED (D-353).
TEST_F(ScanGoneOutputTest, AReloadEndWhileGoneIsNotAppliedAndNotFailed) {
    open(tags_);
    applied();
    lines_hal_.gone.store(true);
    clock_.advance(1);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    const detail::ChannelEnd every{.every = true, .gone = {}, .handovers = {}};
    engine_->request_channel_end(every);
    engine_->scan();
    ASSERT_GT(engine_->stop_cycles(), 0U);
    EXPECT_TRUE(engine_->stop_settled());
    EXPECT_EQ(engine_->fail_safe_state(LAMP_ROW), FailSafeState::PENDING);
    EXPECT_EQ(engine_->fail_safe_failures(), 0U);
    EXPECT_EQ(engine_->journal_not_applied(clock_.monotonic_ns()), 2U);
}

// d1 with the button and the lamp, whose `safe_state` is hold: it has no
// safe value, so a reopen requests it as it is.
class ScanReopenHoldTest : public ScanGoneOutputTest {
protected:
    // A backend that cannot read a line back: no level is found.
    // ScanFoundLevelTest has the levels found (D-411).
    void SetUp() override {
        lines_hal_.finds_no_level = true;
        ScanGoneOutputTest::SetUp();
    }
    [[nodiscard]] std::string source() const override {
        return test::one_device(
                   "          - { name: button, address: { line: 3, "
                   "direction: input } }\n"
                   "          - { name: lamp, access: rw, storage: volatile, "
                   "address: { line: 5, direction: output, at_start: hold } "
                   "}\n") +
               "outputs:\n"
               "  - { name: lamp_cmd, area: a, safe_state: hold, kind: single, "
               "target: d1.lamp, no_feedback: true, on_shutdown: hold, "
               "on_control_loss: { action: hold, after: 0s }, "
               "on_generation_change: hold }\n";
    }
};

// An output with no safe value is reopened as it is (the committee on #525,
// Q2 and rule 2; the SCADA review of PR 596): its level is not known, and
// after a device reset likely the chip's power-on default, so its target
// shows no old level: BAD with NOT_INIT, not the "on" it had. Its reopen is
// counted, no earlier order is written again, and the next OK write
// settles the target as any write does (UNCERTAIN with LOCAL_TIME: a local
// output is never read back, 13.2).
TEST_F(ScanReopenHoldTest, AHeldOutputIsNotInitUntilItsNextOkWrite) {
    open(tags_);
    Order lamp_on = lamp_order();
    ASSERT_TRUE(link_.admit(lamp_on));
    engine_->scan();
    ASSERT_EQ(tags_.point(0, LAMP).value, 1);
    const std::uint32_t writes = lines_hal_.lines[LAMP_LINE].writes;
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();
    lines_hal_.lines[LAMP_LINE].level = false;  // a reset chip's default
    engine_->scan();
    engine_->scan();
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, writes);  // no replay
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_NE(tags_.point(0, LAMP).value, 1);  // not the old "on"
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 1U);
    EXPECT_EQ(engine_->output_name(0, 0), "lamp_cmd");
    Order again = lamp_order();
    ASSERT_TRUE(link_.admit(again));
    engine_->scan();
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    EXPECT_FALSE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(tags_.point(0, LAMP).value, 1);
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 1U);
}

// The same order for a held output: at RUNNING its target already reads
// BAD NOT_INIT and its reopen is counted (the C++ review of PR 596).
TEST_F(ScanReopenHoldTest, AHeldOutputIsSettledBeforeTheDeviceIsRunning) {
    RunningWatch watch(tags_);
    AtRunning seen{};
    watch.on_running([this, &seen] {
        if (engine_ == nullptr) {
            return;
        }
        seen = AtRunning{.quality = tags_.point(0, LAMP).quality,
                         .flags = tags_.point(0, LAMP).flags,
                         .reopens = engine_->uncertain_reopens(0, 0)};
    });
    open(watch);
    Order lamp_on = lamp_order();
    ASSERT_TRUE(link_.admit(lamp_on));
    engine_->scan();
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();
    seen = AtRunning{};
    engine_->scan();
    EXPECT_EQ(seen.quality, tag::Quality::BAD);
    EXPECT_NE(seen.flags & static_cast<std::uint16_t>(SCADA_FLAG_NOT_INIT), 0);
    EXPECT_EQ(seen.reopens, 1U);
}

// D-355's LEVEL (the open after a generation change, at the level this
// process wrote last) is for START only: a REOPEN after a GONE requests an
// output with no safe value as it is, never at its old level, since the
// device that came back replays nothing (D-351).
TEST_F(ScanReopenHoldTest, AReopenNeverUsesTheLevelLastWritten) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::LEVEL;
    lamp.fail_safe.start_level = raw_bool(false);
    lines_hal_.lines[LAMP_LINE].level = true;
    open(tags_);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);  // START: at LEVEL
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();  // the line came back high
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);  // as it was, not LEVEL
    engine_->scan();
    EXPECT_TRUE(lines_hal_.lines[LAMP_LINE].level);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
}

// An output with no safe value opened by a REOPEN that is not after the
// scan's own GONE (the SCADA review of PR 596): a failed open at LEVEL
// retried, or a channel marked by the main thread. Either way its target
// reads NOT_INIT and its reopen is counted for io-output-level-uncertain.
TEST_F(ScanReopenHoldTest, ARetryAfterAFailedLevelOpenIsNotInitAndCounted) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::LEVEL;
    lamp.fail_safe.start_level = raw_bool(true);
    lines_hal_.absent = true;
    (void)opener_->poll(clock_.monotonic_ns());
    lines_hal_.absent = false;
    lines_hal_.lines[LAMP_LINE].level = false;
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns() + max_ns()), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    EXPECT_FALSE(lines_hal_.lines[LAMP_LINE].level);  // not LEVEL
    build(tags_);
    engine_->scan();
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 1U);
}

TEST_F(ScanReopenHoldTest, AChannelMarkedAReopenIsNotInitAndCounted) {
    opener_->reopen_next(0);
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    EXPECT_EQ(lines_hal_.last_open_kind, OpenKind::REOPEN);
    build(tags_);
    engine_->scan();
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 1U);
    // Its level was not set by the open: no `reopen` record (D-399).
    EXPECT_EQ(count_of(journal(*engine_), detail::FailSafeEvent::REOPEN), 0U);
}

// A START of the same output is no reopen: nothing counted.
TEST_F(ScanReopenHoldTest, AStartIsNotCounted) {
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    build(tags_);
    engine_->scan();
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 0U);
}

// The same output where the backend reads the line back: its level found at
// the open is shown, UNCERTAIN with LOCAL_TIME, as after an OK write (the
// committee's Q2 on 107-g3; D-411).
class ScanFoundLevelTest : public ScanReopenHoldTest {
protected:
    void SetUp() override {
        ScanReopenHoldTest::SetUp();
        lines_hal_.finds_no_level = false;
    }
    [[nodiscard]] bool shows(std::int64_t value) const {
        const RecordingTags::Written lamp = tags_.point(0, LAMP);
        return lamp.value == value && lamp.quality == tag::Quality::UNCERTAIN &&
               lamp.flags == static_cast<std::uint16_t>(SCADA_FLAG_LOCAL_TIME);
    }
    static constexpr OutputAt LAMP_CMD{.channel = 0, .device = 0, .output = 0};
};

// At a START too, with no reopen counted, so no WARNING. It is not a level
// this process wrote.
TEST_F(ScanFoundLevelTest, AStartShowsTheLevelFound) {
    lines_hal_.lines[LAMP_LINE].level = true;
    open(tags_);
    EXPECT_TRUE(shows(1));
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 0U);
    EXPECT_FALSE(engine_->last_written(LAMP_CMD).has_value());
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
    EXPECT_TRUE(journal(*engine_).empty());
}

TEST_F(ScanFoundLevelTest, AReopenShowsTheLevelFoundAndIsCounted) {
    open(tags_);
    ASSERT_TRUE(shows(0));
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();  // the line comes back high
    engine_->scan();
    EXPECT_TRUE(shows(1));  // not the level shown before
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 1U);
    EXPECT_EQ(opener_->found_level(0, 0), LineLevel::HIGH);
    EXPECT_EQ(opener_->found_level(0, 1), LineLevel::NOT_KNOWN);
    EXPECT_FALSE(engine_->last_written(LAMP_CMD).has_value());
}

// An output that the open gave a level has none found: its target is left
// as before any write.
TEST_F(ScanFoundLevelTest, AnOutputOpenedAtALevelShowsNoneFound) {
    CompiledOutput& lamp = config_.channels.at(0).devices.at(0).outputs.at(0);
    lamp.fail_safe.at_start = AtStart::LEVEL;
    lamp.fail_safe.start_level = raw_bool(true);
    open(tags_);
    EXPECT_EQ(opener_->found_level(0, 0), LineLevel::NOT_KNOWN);
    EXPECT_EQ(tags_.point(0, LAMP).writes, 0);
}

// Two devices, an output on each: the main thread's level of an output, by
// its place over the devices, is its own line's.
class ScanFoundSecondDeviceTest : public ScanFoundLevelTest {
protected:
    [[nodiscard]] std::string source() const override {
        const std::string first = ScanFoundLevelTest::source();
        const std::size_t outputs = first.find("outputs:\n");
        return first.substr(0, outputs) +
               "      - name: d2\n"
               "        unit_id: 2\n"
               "        points:\n"
               "          - { name: horn, access: rw, storage: volatile, "
               "address: { line: 6, direction: output, at_start: hold } }\n" +
               first.substr(outputs) +
               "  - { name: horn_cmd, area: a, safe_state: hold, kind: single, "
               "target: d2.horn, no_feedback: true, on_shutdown: hold, "
               "on_control_loss: { action: hold, after: 0s }, "
               "on_generation_change: hold }\n";
    }
};

TEST_F(ScanFoundSecondDeviceTest, TheLevelOfAnOutputIsItsOwnLines) {
    lines_hal_.lines[HORN_LINE].level = true;
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    EXPECT_EQ(opener_->found_level(0, 0), LineLevel::LOW);
    EXPECT_EQ(opener_->found_level(0, 1), LineLevel::HIGH);
    EXPECT_EQ(opener_->found_level(0, 2), LineLevel::NOT_KNOWN);
    EXPECT_EQ(opener_->found_level(1, 0), LineLevel::NOT_KNOWN);
}

// An output new at a hand-over has no seed: the level found is shown.
TEST_F(ScanFoundLevelTest, AHandedChannelShowsTheLevelOfANewOutput) {
    lines_hal_.lines[LAMP_LINE].level = true;
    build(tags_);
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal_.open_channel(config_.channels[0], OpenKind::START, state),
              HalStatus::OK);
    EXPECT_EQ(opener_->adopt_handed(0, std::move(state)), nullptr);
    engine_->scan();
    EXPECT_TRUE(shows(1));
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 0U);
}

// An output its backend holds (W1) was never driven by this process: at a
// reopen its target reads BAD NOT_INIT, as any output reopened as it is,
// but its reopen is not counted and logs nothing (D-351).
class ScanReopenBackendHeldTest : public ScanReopenHoldTest {
protected:
    void SetUp() override {
        lines_hal_.holds_outputs = true;
        ScanReopenHoldTest::SetUp();
    }
};

TEST_F(ScanReopenBackendHeldTest, ItsTargetIsNotInitAndItsReopenNotCounted) {
    open(tags_);
    lines_hal_.gone.store(true);
    engine_->scan();
    ASSERT_EQ(engine_->counts(0).gone, 1U);
    reopen();
    engine_->scan();
    EXPECT_EQ(tags_.point(0, LAMP).quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(engine_->uncertain_reopens(0, 0), 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
}

// The end and the reopen under ThreadSanitizer, many times: the scan
// thread gives the state back while the main thread takes it back, closes
// it and hands a new one over; no read reaches a closed state.
TEST_F(ScanGoneTest, EndAndReopenWhileTheScanThreadRuns) {
    ASSERT_EQ(opener_->poll(clock_.monotonic_ns()), NEVER_NS);
    build();
    detail::ScanWorker worker(*engine_, 100'000, 0);
    ASSERT_TRUE(worker.start().ok());
    constexpr std::uint32_t TIMES = 1000;
    std::int64_t now = clock_.monotonic_ns();
    const auto deadline = std::chrono::steady_clock::now() + WAIT;
    std::uint32_t done = 0;
    while (done < TIMES && end_and_reopen_on_thread(now, deadline)) {
        ++done;
    }
    worker.request_stop();
    worker.join();
    EXPECT_TRUE(each_end_closed_once(done, TIMES));
    opener_->stop();
    (void)opener_->close_all();
    EXPECT_EQ(lines_hal_.closes, TIMES + 1);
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

// The main thread's look at the refused regions is stamped with the clock the
// scan judges its age by (the C++ review of PR 558): here one that the
// test moves, whose times are not the system's.
TEST(ScanRunnerRefusals, ALookIsStampedWithTheScansOwnClock) {
    test::TestLines lines;
    const test::TestHal hal(lines);
    test::HalCompiled compiled = test::compile_with(hal, test::io_tree("hold"));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    test::StepClock clock;
    detail::ScanRunner runner(hal, MILLI_NS);
    const std::unique_ptr<detail::ChannelThread> made =
        runner.make_writer(nullptr, std::nullopt, clock, nullptr);
    auto* const scan = dynamic_cast<detail::ScanThread*>(made.get());
    ASSERT_NE(scan, nullptr);
    ASSERT_TRUE(
        runner
            .assign(*scan, compiled.config.channels, clock, 0, nullptr, nullptr)
            .ok());
    // Two looks, at two times of that clock: neither can match by chance.
    for (int look = 0; look < 2; ++look) {
        clock.advance(3'600'000 * MILLI_NS);
        scada_map_status refused{};
        refused.refused_now = 1;
        runner.feed_refusal(SCADA_OK, refused);
        const std::int64_t now = clock.monotonic_ns();
        // Fresh for exactly REFUSAL_MAX_AGE_NS from then on, no longer.
        EXPECT_TRUE(scan->refusals().refused_fresh(
            now + detail::REFUSAL_MAX_AGE_NS, detail::REFUSAL_MAX_AGE_NS));
        EXPECT_FALSE(scan->refusals().refused_fresh(
            now + detail::REFUSAL_MAX_AGE_NS + 1, detail::REFUSAL_MAX_AGE_NS));
    }
    (void)runner.close_all();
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
    EXPECT_EQ(hal.open_channel(compiled.config.channels.at(0), OpenKind::START,
                               state),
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
// A state handed over from the previous generation (D-404): no open, and
// the HANDED take-over writes nothing and journals nothing. The lamp's
// target keeps its value, quality and flags exactly (SCADA's ruling on
// 107-d2c): BAD with COMM_FAIL, as after a write of unknown result, is not
// made better (nor UNCERTAIN) by the hand-over.
TEST_F(ScanOpenTest, AHandedOverTargetKeepsItsQualityAndFlagsExactly) {
    build();
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal_.open_channel(config_.channels[0], OpenKind::START, state),
              HalStatus::OK);
    const std::uint32_t opens = lines_hal_.opens;
    detail::OutputSeed seed;
    seed.state.value = bool_value(true);
    seed.state.quality = tag::Quality::BAD;
    seed.state.flags = SCADA_FLAG_COMM_FAIL;
    constexpr std::int64_t SOURCE_TIME_NS = 1'234;
    seed.state.source_time_ns = SOURCE_TIME_NS;
    opener_->seed(OutputAt{.channel = 0, .device = 0, .output = 0}, seed);
    EXPECT_EQ(opener_->adopt_handed(0, std::move(state)), nullptr);
    EXPECT_EQ(opener_->slot(0).take_over(), TakeOver::HANDED);
    EXPECT_EQ(lines_hal_.opens, opens);  // no open_channel for HANDED
    engine_->scan();
    const RecordingTags::Written lamp = tags_.point(0, LAMP);
    EXPECT_EQ(lamp.quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::COMM_FAIL));
    EXPECT_FALSE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].writes, 0U);
    EXPECT_EQ(lines_hal_.lines[LAMP_LINE].safe_writes, 0U);
    EXPECT_TRUE(journal(*engine_).empty());
}

// The C++ review of PR 663 (M7): a seed G6 set to the safe value is shown
// as an OK write of it, UNCERTAIN with LOCAL_TIME; the lamp's is off.
TEST_F(ScanOpenTest, AHandedOverTargetShowsTheLimitsSafeValue) {
    const RecordingTags::Written lamp =
        handed_with(detail::OutputSeed::Shown::SAFE);
    EXPECT_EQ(lamp.quality, tag::Quality::UNCERTAIN);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::LOCAL_TIME));
    EXPECT_EQ(lamp.value, 0);
}

// M9: a seed whose limit write's result was not known is shown BAD with
// NOT_INIT, never the value before.
TEST_F(ScanOpenTest, AHandedOverTargetOfAnUnknownLimitWriteIsNotInit) {
    const RecordingTags::Written lamp =
        handed_with(detail::OutputSeed::Shown::NOT_KNOWN);
    EXPECT_EQ(lamp.quality, tag::Quality::BAD);
    EXPECT_TRUE(tags_.has_flag(0, LAMP, tag::QualityFlag::NOT_INIT));
}

// The C++ review of PR 663 (nit): a state the opener cannot take is given
// back for its close, never dropped.
TEST_F(ScanOpenTest, AHandedStateOutOfRangeIsGivenBack) {
    build();
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(hal_.open_channel(config_.channels[0], OpenKind::START, state),
              HalStatus::OK);
    HalChannelState* const raw = state.get();
    std::unique_ptr<HalChannelState> back =
        opener_->adopt_handed(config_.channels.size(), std::move(state));
    EXPECT_EQ(back.get(), raw);
    ASSERT_NE(back, nullptr);
    hal_.close_channel(config_.channels[0], *back);
}

// M12: the seed of an output of a channel's second device goes to that
// output's own point, counted past the first device's points.
TEST(ChannelOpenerSeed, AnOutputOfTheSecondDeviceGetsItsOwnSeed) {
    CompiledChannel channel;
    channel.devices.resize(2);
    channel.devices[0].points.resize(2);
    channel.devices[1].points.resize(2);
    channel.devices[0].outputs.resize(1);
    channel.devices[0].outputs[0].point = 1;
    channel.devices[1].outputs.resize(1);
    channel.devices[1].outputs[0].point = 1;
    const std::array<CompiledChannel, 1> channels{std::move(channel)};
    TestLines lines;
    const TestHal hal(lines);
    const StepClock clock;
    ChannelOpener opener(hal, channels, clock);
    opener.seed(OutputAt{.channel = 0, .device = 1, .output = 0},
                detail::OutputSeed{});
    const std::span<std::optional<detail::OutputSeed>> seeds =
        opener.slot(0).seeds();
    ASSERT_EQ(seeds.size(), 4U);
    for (std::size_t point = 0; point < seeds.size(); ++point) {
        EXPECT_EQ(seeds[point].has_value(), point == 3) << point;
    }
}

}  // namespace scada::driver
