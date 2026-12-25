// The scan thread (driver interface contract 13.1, 13.3; #287, D-252): a
// scan per period until a stop, the SCHED_FIFO request that never fails
// hard, overruns, and the loop on the calling thread.

#include "scan_worker.h"

#include "hal_fixture.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/failure.h"
#include "scada/driver/hal.h"
#include "scada/driver/realtime_thread.h"
#include "scada/driver/sample_processing.h"
#include "scada/test/scheduling.h"
#include "scan_engine.h"
#include "scan_hosts.h"
#include "scan_runner.h"
#include "test_hal.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver::test {
namespace {

using detail::ScanChannel;
using detail::ScanEngine;
using detail::ScanWorker;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr auto TIMEOUT = std::chrono::seconds(10);
constexpr std::int64_t MILLISECOND_NS = 1'000'000;

// Counts writes from the scan thread, so that a test waits for them on a
// condition with a timeout.
class CountingTags final : public TagSink {
public:
    SCADA_RT void write_point(
        std::uint32_t /*device*/, std::uint32_t /*point*/,
        const ProcessedSample& /*sample*/) noexcept override {
        // NOLINTNEXTLINE(scada-rt): a test sink, so that a test waits on a condition; conformance tests 3 and 29 run the scan with sinks that take no lock
        const std::lock_guard lock(mutex_);
        ++writes_;
        changed_.notify_all();
    }
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}

    // Waits until at least `count` writes were made; false on the timeout.
    [[nodiscard]] bool wait_for_writes(std::uint64_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, TIMEOUT,
                                 [&] { return writes_ >= count; });
    }
    [[nodiscard]] std::uint64_t writes() {
        const std::lock_guard lock(mutex_);
        return writes_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t writes_ = 0;
};

// Keeps each record as one line: the message, then |KEY=value per field.
class CapturedLines final : public LogSink {
public:
    explicit CapturedLines(std::vector<std::string>& lines, std::mutex& mutex)
        : lines_(&lines), mutex_(&mutex) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        std::string line(record.message);
        for (const LogField& field : record.fields) {
            line +=
                "|" + std::string(field.key) + "=" + std::string(field.value);
        }
        const std::lock_guard lock(*mutex_);
        lines_->push_back(std::move(line));
        return {};
    }

private:
    std::vector<std::string>* lines_;
    std::mutex* mutex_;
};

// One channel of the test HAL, open, behind an engine.
class ScanWorkerTest : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(hal_, io_tree("hold"));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
        const std::array<ScanChannel, 1> channels{
            ScanChannel{.compiled = &config_.channels.at(0),
                        .state = state_.get(),
                        .tags = &tags_,
                        .host = &test::no_control()}};
        auto made = ScanEngine::create(hal_, channels, clock_);
        ASSERT_TRUE(made.ok());
        engine_ = std::move(made).value();
    }

    [[nodiscard]] ScanEngine& engine() { return *engine_; }
    [[nodiscard]] CountingTags& tags() { return tags_; }

    // Runs `worker` with a log queue for three scans; the lines it logged,
    // empty after a failure.
    [[nodiscard]] std::vector<std::string> logged_by(ScanWorker& worker) {
        std::vector<std::string> lines;
        std::mutex mutex;
        Result<Logger> made =
            Logger::create(std::make_unique<CapturedLines>(lines, mutex),
                           {.component = "test"});
        if (!made.ok()) {
            ADD_FAILURE() << "no logger";
            return {};
        }
        Logger logger = std::move(made).value();
        Result<std::shared_ptr<LogQueue>> queue = logger.make_queue(8);
        if (!queue.ok()) {
            ADD_FAILURE() << "no log queue";
            return {};
        }
        worker.set_log(queue.value());
        EXPECT_TRUE(worker.start().ok());
        EXPECT_TRUE(tags_.wait_for_writes(3));
        worker.request_stop();
        worker.join();
        EXPECT_TRUE(logger.flush(std::chrono::milliseconds(10'000)).ok());
        const std::lock_guard lock(mutex);
        return lines;
    }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    SystemClock clock_;
    CountingTags tags_;
    std::unique_ptr<ScanEngine> engine_;
};

// The calling thread's stack: its size, and how many of its bytes are in
// memory (mincore); zero sizes if either cannot be read.
struct StackResidency {
    std::size_t size = 0;
    std::size_t resident = 0;
};

StackResidency stack_residency() noexcept {
    StackResidency out;
    pthread_attr_t attributes{};
    if (::pthread_getattr_np(::pthread_self(), &attributes) != 0) {
        return out;
    }
    void* base = nullptr;
    std::size_t size = 0;
    const bool read = ::pthread_attr_getstack(&attributes, &base, &size) == 0;
    (void)::pthread_attr_destroy(&attributes);
    const long page = ::sysconf(_SC_PAGESIZE);
    if (!read || page <= 0) {
        return out;
    }
    const auto page_bytes = static_cast<std::size_t>(page);
    std::vector<unsigned char> pages((size + page_bytes - 1) / page_bytes);
    if (::mincore(base, size, pages.data()) != 0) {
        return out;
    }
    out.size = size;
    for (const unsigned char flags : pages) {
        if ((flags & 1U) != 0) {
            out.resident += page_bytes;
        }
    }
    return out;
}

// What the cycle hook saw of its thread's stack at the first cycle.
struct FirstCycle {
    std::atomic<bool> seen{false};
    std::atomic<std::size_t> size{0};
    std::atomic<std::size_t> resident{0};
};

void record_first_cycle(void* context) noexcept {
    auto& first = *static_cast<FirstCycle*>(context);
    if (first.seen.load(std::memory_order_acquire)) {
        return;
    }
    const StackResidency stack = stack_residency();
    first.size.store(stack.size, std::memory_order_relaxed);
    first.resident.store(stack.resident, std::memory_order_relaxed);
    first.seen.store(true, std::memory_order_release);
}

TEST_F(ScanWorkerTest, ScansEachPeriodUntilStopped) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    ASSERT_TRUE(worker.start().ok());
    // One input point: one write per scan.
    ASSERT_TRUE(tags().wait_for_writes(10));
    EXPECT_TRUE(worker.running());
    worker.request_stop();
    worker.join();
    const std::uint64_t scans = worker.progress();
    EXPECT_GE(scans, 10U);
    EXPECT_EQ(tags().writes(), scans);
    // Without a priority asked for, nothing was applied.
    EXPECT_FALSE(worker.realtime().applied);
}

TEST_F(ScanWorkerTest, AScanLongerThanThePeriodIsAnOverrun) {
    // A period of 1 ns: every scan takes longer.
    ScanWorker worker(engine(), 1, 0);
    ASSERT_TRUE(worker.start().ok());
    ASSERT_TRUE(tags().wait_for_writes(5));
    worker.request_stop();
    worker.join();
    EXPECT_GT(worker.overruns(), 0U);
}

// A period of 0 or less would make the loop spin: refused at start, and
// the loop on the calling thread returns before any scan.
TEST_F(ScanWorkerTest, APeriodOfZeroOrLessIsRefused) {
    for (const std::int64_t period : {std::int64_t{0}, std::int64_t{-1}}) {
        ScanWorker worker(engine(), period, 0);
        EXPECT_EQ(worker.start().code(), StatusCode::INVALID_ARGUMENT);
        worker.run();
        EXPECT_EQ(worker.progress(), 0U);
    }
    EXPECT_EQ(tags().writes(), 0U);
}

TEST_F(ScanWorkerTest, AStartedWorkerCannotBeStartedAgain) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    ASSERT_TRUE(worker.start().ok());
    EXPECT_FALSE(worker.start().ok());
    worker.request_stop();
    worker.join();
}

// The loop on the calling thread (the probe of conformance test 29): a
// stop asked for before it runs ends it before any scan.
TEST_F(ScanWorkerTest, TheLoopRunsOnTheCallingThreadUntilAStop) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    worker.request_stop();
    worker.run();
    EXPECT_EQ(worker.progress(), 0U);
    EXPECT_EQ(tags().writes(), 0U);
    EXPECT_TRUE(worker.running());
}

// SCHED_FIFO asked for: applied with the capability, refused (EPERM)
// without it; either way the scan goes on (13.1's fallback mode).
TEST_F(ScanWorkerTest, ARealtimeRequestNeverStopsTheScan) {
    ScanWorker worker(engine(), MILLISECOND_NS, 95);
    ASSERT_TRUE(worker.start().ok());
    ASSERT_TRUE(tags().wait_for_writes(3));
    worker.request_stop();
    worker.join();
    const RealtimeOutcome outcome = worker.realtime();
    if (outcome.applied) {
        EXPECT_EQ(outcome.error, 0);
    } else {
        EXPECT_EQ(outcome.error, EPERM);
    }
}

// The outcome of asking for SCHED_FIFO is logged once at the thread's
// start, so that an operator sees a refusal (D-252).
TEST_F(ScanWorkerTest, TheRealtimeOutcomeIsLoggedAtStart) {
    ScanWorker worker(engine(), MILLISECOND_NS, 95);
    const std::vector<std::string> lines = logged_by(worker);
    ASSERT_EQ(lines.size(), 1U);
    const std::string& line = lines.front();
    EXPECT_NE(line.find("|MESSAGE_ID=io-scan-realtime"), std::string::npos);
    EXPECT_NE(line.find("|RT_PRIORITY=95"), std::string::npos);
    const std::string outcome = worker.realtime().applied
                                    ? "|APPLIED=true"
                                    : "|APPLIED=false|ERRNO=EPERM";
    EXPECT_NE(line.find(outcome), std::string::npos) << line;
}

// The scan thread's stack is faulted in before its first cycle (reference
// 4.3; D-312): under the process's MCL_ONFAULT lock its pages are then
// locked, and the cycle takes no stack fault. Three quarters are
// prefaulted; without the prefault only the few pages of the frames in use
// would be.
TEST_F(ScanWorkerTest, TheScanStackIsPrefaultedBeforeTheFirstCycle) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    FirstCycle first;
    worker.set_cycle_hook(&record_first_cycle, &first);
    ASSERT_TRUE(worker.start().ok());
    ASSERT_TRUE(tags().wait_for_writes(2));
    worker.request_stop();
    worker.join();
    ASSERT_TRUE(first.seen.load());
    const std::size_t size = first.size.load();
    ASSERT_GT(size, 0U);
    EXPECT_GE(first.resident.load(), size / 2)
        << first.resident.load() << " of " << size << " bytes resident";
}

// The policy the scan thread runs under, recorded after each cycle.
void record_policy(void* seen) noexcept {
    static_cast<std::atomic<int>*>(seen)->store(::sched_getscheduler(0));
}

// D-349: the scan thread is created under the normal scheduler whatever
// its creator's, then asks for SCHED_FIFO itself: it runs under that when
// granted, else under the normal one (13.1's fallback mode), never under
// its creator's. SCHED_BATCH stands for a creator's real-time policy.
TEST_F(ScanWorkerTest, WithoutAPriorityItRunsUnderTheNormalScheduler) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    std::atomic<int> seen{-1};
    worker.set_cycle_hook(&record_policy, &seen);
    bool started = false;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH,
                                       [&] { started = worker.start().ok(); }));
    ASSERT_TRUE(started);
    ASSERT_TRUE(tags().wait_for_writes(2));
    worker.request_stop();
    worker.join();
    EXPECT_EQ(worker.policy(), ThreadPolicy::NORMAL);
    EXPECT_EQ(seen.load(), SCHED_OTHER);
}

TEST_F(ScanWorkerTest, WithAPriorityItRunsUnderFifoOrTheNormalScheduler) {
    constexpr int PRIORITY = 95;
    ScanWorker worker(engine(), MILLISECOND_NS, PRIORITY);
    std::atomic<int> seen{-1};
    worker.set_cycle_hook(&record_policy, &seen);
    bool started = false;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH,
                                       [&] { started = worker.start().ok(); }));
    ASSERT_TRUE(started);
    ASSERT_TRUE(tags().wait_for_writes(2));
    worker.request_stop();
    worker.join();
    // Granted where the process may take SCHED_FIFO (root, or RLIMIT_RTPRIO),
    // refused with EPERM elsewhere: either way not SCHED_BATCH.
    EXPECT_EQ(seen.load(),
              scada::test::fifo_allowed(PRIORITY) ? SCHED_FIFO : SCHED_OTHER);
}

TEST(TryRealtime, APriorityOutOfRangeIsRefusedWithoutAsking) {
    EXPECT_EQ(try_realtime(0).error, EINVAL);
    EXPECT_FALSE(try_realtime(0).applied);
    EXPECT_EQ(try_realtime(100).error, EINVAL);
    EXPECT_EQ(try_realtime(-1).error, EINVAL);
}

// The scan thread's stall limit (DI 13.1, 2.6; D-305): 3 periods plus
// 1 s; a period that is not above 0 leaves the 1 s alone, and a period so
// long that the sum would overflow saturates instead of wrapping to a
// limit that is already past.
TEST(ScanStallLimit, IsThreePeriodsPlusOneSecond) {
    constexpr std::int64_t SECOND_NS = 1'000 * MILLISECOND_NS;
    EXPECT_EQ(detail::scan_stall_limit_ns(10 * MILLISECOND_NS),
              (30 * MILLISECOND_NS) + SECOND_NS);
    EXPECT_EQ(detail::scan_stall_limit_ns(1), 3 + SECOND_NS);
    EXPECT_EQ(detail::scan_stall_limit_ns(SECOND_NS), 4 * SECOND_NS);
}

TEST(ScanStallLimit, APeriodNotAboveZeroIsOneSecond) {
    constexpr std::int64_t SECOND_NS = 1'000 * MILLISECOND_NS;
    EXPECT_EQ(detail::scan_stall_limit_ns(0), SECOND_NS);
    EXPECT_EQ(detail::scan_stall_limit_ns(-1), SECOND_NS);
    EXPECT_EQ(
        detail::scan_stall_limit_ns(std::numeric_limits<std::int64_t>::min()),
        SECOND_NS);
}

TEST(ScanStallLimit, Saturates) {
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t SECOND_NS = 1'000 * MILLISECOND_NS;
    // The largest period whose limit still fits, and the next one.
    constexpr std::int64_t LARGEST = (MAX - SECOND_NS) / 3;
    EXPECT_EQ(detail::scan_stall_limit_ns(LARGEST), (3 * LARGEST) + SECOND_NS);
    EXPECT_EQ(detail::scan_stall_limit_ns(LARGEST + 1), MAX);
    EXPECT_EQ(detail::scan_stall_limit_ns(MAX), MAX);
}

// --- A re-time (DI 13.1, D-317, D-323) ------------------------------------

using detail::ScanPeriod;

// The next wake is the last wake plus the period: no skipped cycle and no
// catch-up.
TEST(ScanPeriodTest, TheNextWakeIsTheLastWakePlusThePeriod) {
    ScanPeriod period(10 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(0), 10 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(10 * MILLISECOND_NS), 20 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 10 * MILLISECOND_NS);
}

// A period asked for is taken at the next advance, the cycle boundary, and
// not before: the limit's period does not move until the scan thread
// takes it.
TEST(ScanPeriodTest, ARetimeIsTakenAtTheNextCycleBoundary) {
    ScanPeriod period(10 * MILLISECOND_NS);
    ASSERT_TRUE(period.request(100 * MILLISECOND_NS));
    EXPECT_EQ(period.wanted_ns(), 100 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 10 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(50 * MILLISECOND_NS), 150 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(150 * MILLISECOND_NS), 250 * MILLISECOND_NS);
}

// 100 ms to 10 ms: the cycle that straddles the change keeps the longer
// period's limit, and the new period's applies from the next boundary, once
// the first full cycle at it has run.
TEST(ScanPeriodTest, TheStraddlingCycleKeepsTheLongerLimitGoingFaster) {
    ScanPeriod period(100 * MILLISECOND_NS);
    ASSERT_TRUE(period.request(10 * MILLISECOND_NS));
    EXPECT_EQ(period.advance(0), 10 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 100 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(10 * MILLISECOND_NS), 20 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 10 * MILLISECOND_NS);
    EXPECT_EQ(detail::scan_stall_limit_ns(period.limit_period_ns()),
              (30 * MILLISECOND_NS) + (1'000 * MILLISECOND_NS));
}

// 10 ms to 100 ms: the longer limit applies from the boundary that takes
// it, before the first sleep at the new period.
TEST(ScanPeriodTest, TheLongerLimitAppliesBeforeTheFirstLongerSleep) {
    ScanPeriod period(10 * MILLISECOND_NS);
    ASSERT_TRUE(period.request(100 * MILLISECOND_NS));
    EXPECT_EQ(period.advance(0), 100 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 100 * MILLISECOND_NS);
    (void)period.advance(100 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 100 * MILLISECOND_NS);
}

// Two periods asked for between two boundaries: the last is taken, and the
// straddling cycle is allowed the longer of it and the one it ran at.
TEST(ScanPeriodTest, OnlyTheLastPeriodAskedForIsTaken) {
    ScanPeriod period(50 * MILLISECOND_NS);
    ASSERT_TRUE(period.request(100 * MILLISECOND_NS));
    ASSERT_TRUE(period.request(10 * MILLISECOND_NS));
    EXPECT_EQ(period.advance(0), 10 * MILLISECOND_NS);
    EXPECT_EQ(period.limit_period_ns(), 50 * MILLISECOND_NS);
}

// A period of 0 or less would make the loop spin: refused, and nothing
// changes.
TEST(ScanPeriodTest, APeriodOfZeroOrLessIsRefused) {
    ScanPeriod period(10 * MILLISECOND_NS);
    EXPECT_FALSE(period.request(0));
    EXPECT_FALSE(period.request(-1));
    EXPECT_EQ(period.wanted_ns(), 10 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(0), 10 * MILLISECOND_NS);
}

TEST(ScanPeriodTest, TheNextWakeSaturates) {
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    ScanPeriod period(10 * MILLISECOND_NS);
    EXPECT_EQ(period.advance(MAX - 1), MAX);
}

// Waits until `done` holds or the timeout passes; whether it held.
template <typename Done>
[[nodiscard]] bool eventually(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + TIMEOUT;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// A running scan re-timed from another thread takes each period at a cycle
// boundary, both ways, and keeps scanning; the limit's period follows.
TEST_F(ScanWorkerTest, ARunningScanIsRetimedBothWays) {
    ScanWorker worker(engine(), MILLISECOND_NS, 0);
    ASSERT_TRUE(worker.start().ok());
    ASSERT_TRUE(tags().wait_for_writes(3));
    ASSERT_TRUE(worker.set_period(20 * MILLISECOND_NS));
    EXPECT_TRUE(eventually(
        [&] { return worker.limit_period_ns() == 20 * MILLISECOND_NS; }));
    const std::uint64_t slower = worker.progress();
    ASSERT_TRUE(tags().wait_for_writes(slower + 3));
    ASSERT_TRUE(worker.set_period(MILLISECOND_NS));
    EXPECT_TRUE(
        eventually([&] { return worker.limit_period_ns() == MILLISECOND_NS; }));
    const std::uint64_t faster = worker.progress();
    EXPECT_TRUE(tags().wait_for_writes(faster + 20));
    EXPECT_FALSE(worker.set_period(0));
    worker.request_stop();
    worker.join();
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
