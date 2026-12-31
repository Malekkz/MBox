// The scan thread's rebuild in place (#107 107-d2d-1; D-404): a pause that
// ends the worker's loop without the states of a stop, a rebuild of other
// channels on the same thread, and the stops and failures around both
// (the C++ review's conditions on the d2d-1 lifecycle).

#include "channel_opener.h"
#include "channel_thread.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "helper_thread.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "system_tags.h"
#include "tag_writer.h"
#include "test_hal.h"

#include <gtest/gtest.h>
#include <sched.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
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
using detail::ChannelThread;
using detail::ScanEngine;
using detail::ScanThread;
using test::compile_with;
using test::HalCompiled;
using test::StepClock;
using test::TestHal;
using test::TestLines;

constexpr std::int64_t PERIOD_NS = 1'000'000;
constexpr std::chrono::seconds WAIT{30};
constexpr std::size_t POINTS = 3;
constexpr std::size_t OUTPUTS = 2;

// d1 with a button, a lamp and a horn; `name` names the channel.
std::string tree() {
    return test::one_device(
               "          - { name: button, address: { line: 3, direction: "
               "input } }\n"
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n"
               "          - { name: horn, access: rw, storage: volatile, "
               "address: { line: 6, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe }\n"
           "  - { name: horn_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.horn, no_feedback: true, on_shutdown: hold }\n";
}

// The handles of one channel of `tree()`, as the driver resolves them; no
// tag database: every write is refused, which the scan counts and goes on.
std::vector<detail::ScanBegin> one_channel_begin() {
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

[[nodiscard]] bool eventually(const std::function<bool()>& done) {
    const auto until = std::chrono::steady_clock::now() + WAIT;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The system tags' writes, from the scan thread: by handle, the bits last
// written and how many writes (C++'s V2/V4 on PR 682: which sinks published
// the stopped states).
struct Written {
    std::uint64_t bits = 0;
    std::size_t count = 0;
};
std::mutex& written_mutex() {
    static std::mutex mutex;
    return mutex;
}
std::map<std::uint32_t, Written>& written() {
    static std::map<std::uint32_t, Written> by_handle;
    return by_handle;
}
int record_write(scada_ctx* /*ctx*/, std::uint32_t handle,
                 const scada_value* value) {
    const std::scoped_lock lock(written_mutex());
    Written& each = written()[handle];
    each.bits = value->value;
    ++each.count;
    return SCADA_OK;
}
[[nodiscard]] Written written_to(std::uint32_t handle) {
    const std::scoped_lock lock(written_mutex());
    const auto found = written().find(handle);
    return found == written().end() ? Written{} : found->second;
}
// The first handle of the old set's system tags, and of the new set's.
constexpr std::uint32_t OLD_SYSTEM = 0;
constexpr std::uint32_t NEW_SYSTEM = 1'000;

// `one_channel_begin()` whose system tags (of `channel`) are recorded under
// handles from `first`.
std::vector<detail::ScanBegin> recorded_begin(const CompiledChannel& channel,
                                              std::uint32_t first) {
    std::vector<detail::ScanBegin> begins = one_channel_begin();
    detail::SystemTagHandles& handles = begins.front().system;
    handles.groups = channel.poll_groups.size();
    handles.devices = channel.devices.size();
    handles.identity_texts.resize(handles.devices);
    handles.write = &record_write;
    const std::size_t slots = detail::CHANNEL_SIGNALS + handles.groups +
                              (handles.devices * detail::DEVICE_SIGNALS);
    for (std::size_t slot = 0; slot < slots; ++slot) {
        handles.slots.push_back(detail::SystemSlot{
            .handle = first + static_cast<std::uint32_t>(slot),
            .type = SCADA_TYPE_INT64});
    }
    return begins;
}

class ScanThreadRebuild : public ::testing::Test {
protected:
    void SetUp() override {
        first_ = compile_with(hal_, tree());
        ASSERT_TRUE(first_.status.ok()) << first_.errors;
        next_ = compile_with(hal_, tree());
        ASSERT_TRUE(next_.status.ok()) << next_.errors;
        thread_ = std::make_unique<ScanThread>(
            nullptr, std::nullopt, clock_, &scada_tag_write, hal_, PERIOD_NS);
        ASSERT_TRUE(thread_->start().ok());
        first_opener_ = std::make_unique<ChannelOpener>(
            hal_, first_.config.channels, clock_);
        thread_->assign(first_.config.channels, *first_opener_, 0, nullptr);
        {
            const std::scoped_lock lock(written_mutex());
            written().clear();
        }
        thread_->begin(
            recorded_begin(first_.config.channels.front(), OLD_SYSTEM));
        (void)first_opener_->poll(clock_.monotonic_ns());
        ASSERT_TRUE(reads_go_on());
    }

    void TearDown() override {
        thread_->request_stop();
        EXPECT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
        (void)thread_->release_retired();
        // The openers close what they opened, once no thread scans them.
        if (next_opener_) {
            (void)next_opener_->close_all();
        }
        (void)first_opener_->close_all();
    }

    // The scan reads again from now on.
    [[nodiscard]] bool reads_go_on() {
        const std::uint64_t before = thread_->counts(0).reads;
        return eventually(
            [&] { return thread_->counts(0).reads > before + 2; });
    }

    // Paused for a rebuild.
    void pause() {
        ASSERT_TRUE(thread_->pause_for_rebuild());
        ASSERT_TRUE(eventually([&] { return thread_->paused(); }));
    }

    // `next_`'s channels given to the paused thread, with their opener.
    [[nodiscard]] bool give_next(std::vector<detail::ScanBegin> begins = {}) {
        if (begins.empty()) {
            begins = recorded_begin(next_.config.channels.front(), NEW_SYSTEM);
        }
        // Made once: a refused call must not free the opener a rebuild
        // given before still uses.
        if (!next_opener_) {
            next_opener_ = std::make_unique<ChannelOpener>(
                hal_, next_.config.channels, clock_);
        }
        return thread_->rebuild(next_.config.channels, *next_opener_, 0,
                                nullptr, std::move(begins), {}, 0);
    }

    // The old sinks published the stopped states (`SystemTags::stopped`):
    // the channel's state last written DISCONNECTED, the device's
    // CONNECTING; and the new set's sinks wrote nothing.
    [[nodiscard]] ::testing::AssertionResult old_sinks_stopped() const {
        const auto channel_state = static_cast<std::uint32_t>(
            OLD_SYSTEM +
            static_cast<std::uint32_t>(detail::ChannelSignal::STATE));
        const auto device_state = static_cast<std::uint32_t>(
            OLD_SYSTEM + detail::CHANNEL_SIGNALS +
            first_.config.channels.front().poll_groups.size() +
            static_cast<std::uint32_t>(detail::DeviceSignal::STATE));
        const Written channel = written_to(channel_state);
        const Written device = written_to(device_state);
        if (channel.bits !=
                static_cast<std::uint64_t>(ChannelLink::DISCONNECTED) ||
            device.bits !=
                static_cast<std::uint64_t>(DeviceStatus::CONNECTING)) {
            return ::testing::AssertionFailure()
                   << "the old sinks' states: channel " << channel.bits << " ("
                   << channel.count << " writes), device " << device.bits;
        }
        for (std::uint32_t slot = 0; slot < NEW_SYSTEM; ++slot) {
            if (written_to(NEW_SYSTEM + slot).count != 0) {
                return ::testing::AssertionFailure()
                       << "the new set's sinks wrote handle "
                       << NEW_SYSTEM + slot;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // The new opener opens its channel, as the runner's poll does.
    void open_next() { (void)next_opener_->poll(clock_.monotonic_ns()); }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    TestLines lines_;
    TestHal hal_{lines_};
    StepClock clock_;
    HalCompiled first_;
    HalCompiled next_;
    std::unique_ptr<ScanThread> thread_;
    std::unique_ptr<ChannelOpener> first_opener_;
    std::unique_ptr<ChannelOpener> next_opener_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// A stop while paused ends as a stop while running: the thread returns
// DONE, not FAILED, and joins; nothing was rebuilt.
TEST_F(ScanThreadRebuild, AStopWhilePausedPublishesTheStoppedStatesAndEnds) {
    pause();
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::RUNNING);
    thread_->request_stop();
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::DONE);
    EXPECT_EQ(thread_->rebuilds(), 0U);
    EXPECT_TRUE(old_sinks_stopped());
}

// The rebuild serves the new channels on the same thread: its engine is
// another, the old one alive until released, and the scan reads again.
TEST_F(ScanThreadRebuild, ARebuildServesTheNewChannelsOnTheSameThread) {
    ScanEngine* const old_engine = thread_->engine();
    ASSERT_NE(old_engine, nullptr);
    pause();
    ASSERT_TRUE(give_next());
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    EXPECT_FALSE(thread_->paused());
    EXPECT_NE(thread_->engine(), old_engine);
    open_next();
    EXPECT_TRUE(reads_go_on());
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::RUNNING);
}

// C++ (e), test 1: a stop and a rebuild both given before the thread
// wakes: the stop wins, nothing new is built, and the thread ends DONE.
TEST_F(ScanThreadRebuild, AStopBeforeTheRebuildIsTakenWins) {
    pause();
    thread_->request_stop();
    (void)give_next();
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::DONE);
    EXPECT_EQ(thread_->rebuilds(), 0U);
}

// C++ (f), test 3: a rebuild whose build fails (here handles for another
// channel count, as a failed allocation is handled) ends the thread as a
// start's failed build: FAILED, with its reason; the old sinks published
// the stop.
TEST_F(ScanThreadRebuild, AFailedRebuildEndsTheThreadAsAFailedBuild) {
    pause();
    ASSERT_TRUE(give_next(std::vector<detail::ScanBegin>(2)));
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::FAILED);
    EXPECT_FALSE(thread_->failure().ok());
    EXPECT_EQ(thread_->rebuilds(), 0U);
    EXPECT_TRUE(old_sinks_stopped());
}

// The retired set lives until it is released: the old engine is still
// whole after the rebuild (under the address sanitizer), and freed by
// release_retired, once.
TEST_F(ScanThreadRebuild, RetiredObjectsLiveUntilReleased) {
    ScanEngine* const old_engine = thread_->engine();
    ASSERT_NE(old_engine, nullptr);
    pause();
    ASSERT_TRUE(give_next());
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    EXPECT_EQ(old_engine->channel_count(), 1U);  // still alive
    EXPECT_TRUE(thread_->release_retired());
    EXPECT_FALSE(thread_->release_retired());
}

// Calls out of phase are refused and change nothing: a rebuild before a
// pause, a release before a rebuild, a second pause while one is asked;
// and C++ (a), test 5: a pause while a retired set is held, until it is
// released.
TEST_F(ScanThreadRebuild, ACallOutOfPhaseIsRefused) {
    EXPECT_FALSE(give_next());
    EXPECT_FALSE(thread_->release_retired());
    pause();
    EXPECT_FALSE(thread_->pause_for_rebuild());
    ASSERT_TRUE(give_next());
    EXPECT_FALSE(give_next());  // given once
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    open_next();
    ASSERT_TRUE(reads_go_on());
    EXPECT_FALSE(thread_->pause_for_rebuild());  // the old set is held
    EXPECT_TRUE(thread_->release_retired());
    EXPECT_TRUE(thread_->pause_for_rebuild());
    EXPECT_TRUE(eventually([&] { return thread_->paused(); }));
}

// What the rebuilt engine holds of channel 0 before its first cycle, read
// on the scan thread (set_rebuilt_hold).
struct Seen {
    ScanThread* thread = nullptr;
    ChannelLink link = ChannelLink::DISCONNECTED;
    std::uint64_t connects = 0;
    DeviceStatus state = DeviceStatus::CONNECTING;
    bool published = false;
    std::uint64_t requests = 0;
};

void look(void* context) {
    auto* const seen = static_cast<Seen*>(context);
    const detail::LocalChannel* const local = seen->thread->engine()->local(0);
    if (local == nullptr || local->devices.empty()) {
        return;
    }
    seen->link = local->link;
    seen->connects = local->connects;
    seen->state = local->devices.front().state;
    seen->published = local->devices.front().published;
    seen->requests = local->devices.front().counts.requests;
}

// The carry (D-404's rebuild in place): the rebuilt engine takes over the
// channel's link and counts and the device's state, so that nothing is
// published again: the device stays RUNNING, never CONNECTING, before the
// new opener has even opened its channel; its requests go on from the old
// count. Without the carry (the mutant), the device reads CONNECTING and
// the counts start at 0.
TEST_F(ScanThreadRebuild, ARebuildWritesNoNotInitAndCarriesEveryKeptPoint) {
    pause();
    const detail::LocalChannel* const old = thread_->engine()->local(0);
    ASSERT_NE(old, nullptr);
    ASSERT_FALSE(old->devices.empty());
    // The old engine's loop has ended: read here with no race.
    const std::uint64_t old_connects = old->connects;
    const std::uint64_t old_requests = old->devices.front().counts.requests;
    ASSERT_EQ(old->devices.front().state, DeviceStatus::RUNNING);
    ASSERT_GT(old_requests, 0U);
    Seen seen{.thread = thread_.get()};
    thread_->set_rebuilt_hold(&look, &seen);
    std::vector<detail::EngineCarry> carry(1);
    carry.front().old_channel = 0;
    carry.front().old_points = {0, 1, 2};
    next_opener_ =
        std::make_unique<ChannelOpener>(hal_, next_.config.channels, clock_);
    ASSERT_TRUE(thread_->rebuild(next_.config.channels, *next_opener_, 0,
                                 nullptr, one_channel_begin(), std::move(carry),
                                 0));
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    EXPECT_EQ(seen.state, DeviceStatus::RUNNING);
    EXPECT_TRUE(seen.published);
    EXPECT_EQ(seen.link, old->link);
    EXPECT_EQ(seen.connects, old_connects);
    EXPECT_EQ(seen.requests, old_requests);
}

// A stop asked on the scan thread, from a test's hold.
void stop_now(void* context) {
    static_cast<ScanThread*>(context)->request_stop();
}

// C++ (e), test 2: a stop just before the rebuild's first tag write, its
// set built aside: the new set is dropped, nothing is rebuilt, and the old
// sinks publish the stop (DONE).
TEST_F(ScanThreadRebuild, AStopJustBeforeTheFirstWriteDropsTheNewSet) {
    thread_->set_aside_hold(&stop_now, thread_.get());
    pause();
    ASSERT_TRUE(give_next());
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::DONE);
    EXPECT_EQ(thread_->rebuilds(), 0U);
    EXPECT_TRUE(old_sinks_stopped());
}

// Test 2, the other side: a stop just after the first tag write (the new
// set published): the new engine ends as at any stop, with the new sinks,
// before its first cycle; the rebuild counts, and the thread ends DONE.
TEST_F(ScanThreadRebuild, AStopJustAfterTheFirstWriteEndsTheNewEngine) {
    thread_->set_rebuilt_hold(&stop_now, thread_.get());
    pause();
    ASSERT_TRUE(give_next());
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::DONE);
    EXPECT_EQ(thread_->rebuilds(), 1U);
}

// Test 4: a stop right after the new RUNNING reaches the new worker, which
// reads: it ends as a stop of the new engine.
TEST_F(ScanThreadRebuild, AStopOfTheRebuiltWorkerEndsAsAStop) {
    pause();
    ASSERT_TRUE(give_next());
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    open_next();
    ASSERT_TRUE(reads_go_on());
    thread_->request_stop();
    ASSERT_TRUE(eventually([&] { return thread_->returned(); }));
    EXPECT_EQ(thread_->phase(), ChannelThread::Phase::DONE);
}

// The scan thread's policy, read on it during the rebuild.
void policy_now(void* context) {
    *static_cast<int*>(context) = ::sched_getscheduler(0);
}

// C++ (g), test 7: the rebuild runs under the normal scheduler, whatever
// the old worker had (SCHED_FIFO here, where it can be had); the new
// worker asks for SCHED_FIFO again, as at the start, and gets the same
// outcome. Where SCHED_FIFO cannot be had, both read SCHED_OTHER and only
// the outcomes are compared.
TEST_F(ScanThreadRebuild, TheRebuildRunsUnderTheNormalScheduler) {
    constexpr int PRIORITY = 1;
    // A thread of its own, asking for SCHED_FIFO.
    thread_->request_stop();
    ASSERT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
    thread_ = std::make_unique<ScanThread>(nullptr, std::nullopt, clock_,
                                           &scada_tag_write, hal_, PERIOD_NS);
    ASSERT_TRUE(thread_->start().ok());
    (void)first_opener_->close_all();
    first_opener_ =
        std::make_unique<ChannelOpener>(hal_, first_.config.channels, clock_);
    thread_->assign(first_.config.channels, *first_opener_, PRIORITY, nullptr);
    thread_->begin(one_channel_begin());
    (void)first_opener_->poll(clock_.monotonic_ns());
    bool first_applied = false;
    ASSERT_TRUE(eventually([&] {
        return ScanThread::realtime_decided(thread_.get(), first_applied);
    }));
    int during = -1;
    thread_->set_rebuilt_hold(&policy_now, &during);
    pause();
    next_opener_ =
        std::make_unique<ChannelOpener>(hal_, next_.config.channels, clock_);
    ASSERT_TRUE(thread_->rebuild(next_.config.channels, *next_opener_, PRIORITY,
                                 nullptr, one_channel_begin(), {}, 0));
    ASSERT_TRUE(eventually([&] { return thread_->rebuilds() == 1U; }));
    EXPECT_EQ(during, SCHED_OTHER);
    bool next_applied = !first_applied;
    EXPECT_TRUE(eventually([&] {
        return ScanThread::realtime_decided(thread_.get(), next_applied);
    }));
    EXPECT_EQ(next_applied, first_applied);
}

// Two channels of `tree()`'s device, c1 and c2: another channel count.
std::string two_channels() {
    constexpr std::string_view OUTPUTS_KEY = "outputs:\n";
    std::string text = tree();
    const std::string one = text.substr(0, text.find(OUTPUTS_KEY));
    std::string second = one.substr(one.find("  - protocol"));
    for (const auto& [from, to] :
         {std::pair<std::string_view, std::string_view>{"c1.yaml", "c2.yaml"},
          {"name: c1", "name: c2"},
          {"name: d1", "name: d2"}}) {
        second.replace(second.find(from), from.size(), to);
    }
    text.insert(text.find(OUTPUTS_KEY), second);
    return text;
}

// Every record a logger delivered: its message.
class Records final : public LogSink {
public:
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        const std::scoped_lock lock(mutex_);
        try {
            lines_.emplace_back(record.message);
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }
    [[nodiscard]] std::size_t size() {
        const std::scoped_lock lock(mutex_);
        return lines_.size();
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

// The runner over one channel of `tree()`, running; `next_` has two.
class ScanRunnerRebuild : public ::testing::Test {
protected:
    static constexpr std::size_t QUEUE_RECORDS = 64;

    void SetUp() override {
        make_log();
        ASSERT_FALSE(HasFatalFailure());
        compile();
        ASSERT_FALSE(HasFatalFailure());
        start();
    }

    void make_log() {
        auto sink = std::make_unique<Records>();
        records_ = sink.get();
        Result<Logger> made =
            Logger::create(std::move(sink), {.component = "unit-test"});
        ASSERT_TRUE(made.ok());
        logger_ = std::make_unique<Logger>(std::move(made).value());
        Result<std::shared_ptr<LogQueue>> queue =
            logger_->make_queue(QUEUE_RECORDS);
        ASSERT_TRUE(queue.ok());
        queue_ = queue.value();
    }

    void compile() {
        first_ = compile_with(hal_, tree());
        ASSERT_TRUE(first_.status.ok()) << first_.errors;
        next_ = compile_with(hal_, two_channels());
        ASSERT_TRUE(next_.status.ok()) << next_.errors;
        ASSERT_EQ(next_.config.channels.size(), 2U);
    }

    // The scan over `first_`, reading.
    void start() {
        thread_ = runner_.make_writer(nullptr, std::nullopt, clock_,
                                      &scada_tag_write);
        ASSERT_TRUE(thread_->start().ok());
        ASSERT_TRUE(runner_
                        .assign(*thread_, first_.config.channels, clock_, 0,
                                queue_, nullptr)
                        .ok());
        scan().begin(one_channel_begin());
        (void)runner_.poll(clock_.monotonic_ns());
        ASSERT_TRUE(eventually([&] { return scan().counts(0).reads > 2; }));
    }

    void TearDown() override {
        thread_->request_stop();
        EXPECT_TRUE(eventually([&] { return thread_->join_if_returned(); }));
        (void)runner_.release_retired();
        (void)runner_.close_all();
        runner_.release();
    }

    [[nodiscard]] ScanThread& scan() {
        return dynamic_cast<ScanThread&>(*thread_);
    }

    // The records the logger delivered so far.
    [[nodiscard]] std::size_t logged() {
        EXPECT_TRUE(logger_->flush(WAIT).ok());
        return records_->size();
    }

    // Polls `times` times: each answers NEVER_NS.
    void poll_quietly(int times) {
        for (int poll = 0; poll < times; ++poll) {
            EXPECT_EQ(runner_.poll(clock_.monotonic_ns()), NEVER_NS);
        }
    }

    // `next_`'s two channels given to the paused scan.
    void rebuild_two() {
        std::vector<detail::ScanBegin> begins = one_channel_begin();
        begins.push_back(one_channel_begin().front());
        ASSERT_TRUE(runner_
                        .rebuild(next_.config.channels, std::move(begins), {},
                                 0, nullptr, 0)
                        .ok());
    }

    // Polls until `done`.
    [[nodiscard]] bool polled_until(const std::function<bool()>& done) {
        return eventually([&] {
            (void)runner_.poll(clock_.monotonic_ns());
            return done();
        });
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the parts the tests drive
    TestLines lines_;
    TestHal hal_{lines_};
    StepClock clock_;
    Records* records_ = nullptr;  // the logger's
    std::unique_ptr<Logger> logger_;
    std::shared_ptr<LogQueue> queue_;
    HalCompiled first_;
    HalCompiled next_;
    detail::ScanRunner runner_{hal_, PERIOD_NS, nullptr};
    std::unique_ptr<ChannelThread> thread_;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

// C++ (c), test 6: between the pause and the main thread seeing the rebuild
// run, the runner's poll opens nothing and logs nothing; then its records
// are the new configuration's (here two channels where there was one),
// which the polls after use, under the address sanitizer.
TEST_F(ScanRunnerRebuild,
       ThePollDuringThePauseLogsNothingAndThenUsesTheNewRecords) {
    constexpr int POLLS = 10;
    ASSERT_TRUE(runner_.pause());
    ASSERT_TRUE(eventually([&] { return runner_.paused(); }));
    const std::size_t before = logged();
    poll_quietly(POLLS);
    EXPECT_EQ(logged(), before);
    rebuild_two();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(polled_until([&] { return !runner_.rebuilding(); }));
    EXPECT_EQ(scan().channel_name(1), "c2");
    EXPECT_TRUE(polled_until([&] { return scan().counts(1).reads > 2; }));
    EXPECT_TRUE(runner_.release_retired());
}

// #687: a state handed over to the rebuild, for a channel the new
// configuration has past the old one's count, placed on a helper. The
// helper is the new records' (prepared aside), so the placement is taken,
// the channel is served through it after the swap, and nothing reopens it:
// the only open after the hand-over is the new opener's of channel 0.
// Before the fix the old records had no helper for index 1: the placement
// was refused and the channel closed and opened again.
TEST_F(ScanRunnerRebuild, AStateHandedOntoAHelperPastTheOldCountIsServed) {
    ASSERT_TRUE(runner_.pause());
    ASSERT_TRUE(eventually([&] { return runner_.paused(); }));
    ASSERT_TRUE(runner_.prepare_rebuild(next_.config.channels).ok());
    std::unique_ptr<HalChannelState> state;
    ASSERT_EQ(
        hal_.open_channel(next_.config.channels.at(1), OpenKind::START, state),
        HalStatus::OK);
    const std::uint32_t opens = lines_.opens;
    lines_.placement.helper = true;
    EXPECT_EQ(runner_.adopt_handed(1, std::move(state)), nullptr);
    // Built on the new records (C++ on PR 690): their channel 1 and the new
    // opener's mailbox 1, never the old configuration's.
    const detail::HelperThread::Setup* const setup = runner_.helper_setup(1);
    ASSERT_NE(setup, nullptr);
    EXPECT_EQ(setup->channel, &next_.config.channels.at(1));
    ASSERT_NE(runner_.target_opener(), nullptr);
    EXPECT_EQ(setup->mailbox, &runner_.target_opener()->mailbox(1));
    EXPECT_EQ(setup->index, 1U);
    std::vector<detail::ScanBegin> begins = one_channel_begin();
    begins.push_back(one_channel_begin().front());
    ASSERT_TRUE(runner_
                    .start_rebuild(next_.config.channels, std::move(begins), {},
                                   0, nullptr, 0)
                    .ok());
    ASSERT_TRUE(polled_until([&] { return !runner_.rebuilding(); }));
    EXPECT_TRUE(polled_until([&] { return scan().counts(1).reads > 2; }));
    EXPECT_TRUE(polled_until([&] { return lines_.opens > opens; }));
    EXPECT_EQ(lines_.opens, opens + 1);  // channel 0's, never channel 1's
    EXPECT_TRUE(runner_.release_retired());
}

// C++'s V3 on PR 682, the same with something due during the pause: the
// scan is paused before the runner's first poll, so its channel's open is
// due. The polls during the pause make no open and no record; the first
// open is the new opener's, once the main thread has seen the rebuild run.
class ScanRunnerRebuildDue : public ScanRunnerRebuild {
protected:
    void SetUp() override {
        make_log();
        ASSERT_FALSE(HasFatalFailure());
        compile();
        ASSERT_FALSE(HasFatalFailure());
        thread_ = runner_.make_writer(nullptr, std::nullopt, clock_,
                                      &scada_tag_write);
        ASSERT_TRUE(thread_->start().ok());
        ASSERT_TRUE(runner_
                        .assign(*thread_, first_.config.channels, clock_, 0,
                                queue_, nullptr)
                        .ok());
        scan().begin(one_channel_begin());
        // Running, its channel never opened: no poll yet.
        ASSERT_TRUE(eventually([&] { return scan().engine() != nullptr; }));
    }
};

TEST_F(ScanRunnerRebuildDue, AnOpenDueDuringThePauseWaitsForTheSwap) {
    constexpr int POLLS = 10;
    ASSERT_TRUE(runner_.pause());
    ASSERT_TRUE(eventually([&] { return runner_.paused(); }));
    ASSERT_EQ(lines_.opens, 0U);
    const std::size_t before = logged();
    poll_quietly(POLLS);
    EXPECT_EQ(lines_.opens, 0U);
    EXPECT_EQ(logged(), before);
    rebuild_two();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(polled_until([&] { return !runner_.rebuilding(); }));
    // The swap seen: from here on the new opener opens its channels.
    EXPECT_TRUE(polled_until([&] { return lines_.opens >= 2U; }));
    EXPECT_TRUE(polled_until([&] { return scan().counts(1).reads > 2; }));
    EXPECT_TRUE(runner_.release_retired());
}

}  // namespace
}  // namespace scada::driver
