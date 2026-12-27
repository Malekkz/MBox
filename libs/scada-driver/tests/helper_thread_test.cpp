// A helper thread of `scada-io` (driver interface contract 13.1, 13.5;
// D-359): its priority below the scan's, its creation under the normal
// scheduler whatever its creator's (D-349), and a request served through
// its channel's mailbox. SCHED_BATCH stands for a creator's real-time
// policy: it needs no privilege.
#include "../src/helper_thread.h"

#include <gtest/gtest.h>
#include <sched.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "../src/helper_mailbox.h"
#include "../src/scan_worker.h"
#include "compile_fixture.h"
#include "hal_fixture.h"
#include "scada/common/clock.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/test/scheduling.h"
#include "sim_transport.h"
#include "test_hal.h"

namespace scada::driver::test {
namespace {

using detail::HelperMailbox;
using detail::HelperPriority;
using detail::HelperRealtime;
using detail::HelperResult;
using detail::HelperThread;
using detail::ScanPeriod;

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::chrono::seconds LIMIT{10};
constexpr std::int64_t ONE_SECOND_NS = 1'000'000'000;
constexpr std::int64_t SHORT_WAIT_NS = 50'000'000;
constexpr std::int64_t PERIOD_NS = 10'000'000;

TEST(HelperPriority, IsOneBelowTheScansWhenTheScanIsRealTime) {
    const HelperPriority below = detail::helper_priority(50, true);
    EXPECT_EQ(below.priority, 49);
    EXPECT_EQ(below.reason, HelperRealtime::APPLIED);
}

TEST(HelperPriority, IsNoneWithoutTheScansOrBelowOne) {
    EXPECT_EQ(detail::helper_priority(50, false).priority, 0);
    EXPECT_EQ(detail::helper_priority(50, false).reason,
              HelperRealtime::SCAN_NOT_REALTIME);
    EXPECT_EQ(detail::helper_priority(1, true).priority, 0);
    EXPECT_EQ(detail::helper_priority(1, true).reason, HelperRealtime::CLAMPED);
}

// Waits for `done` within LIMIT: true once it held. `done` is called until
// it holds and never after, so it may take something.
template <typename Done>
bool within_limit(const Done& done) {
    const auto until = std::chrono::steady_clock::now() + LIMIT;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// The name the kernel holds for thread `thread` of this process.
std::string thread_name(pid_t thread) {
    std::ifstream comm("/proc/self/task/" + std::to_string(thread) + "/comm");
    std::string name;
    std::getline(comm, name);
    return name;
}

// A read that holds its caller until released, as a call stuck in the
// kernel would, through the test HAL's `before_read`.
class HeldRead {
public:
    explicit HeldRead(TestLines& lines) {
        lines.before_read = [this] {
            in_call_.store(true);
            while (!released_.load()) {
                std::this_thread::yield();
            }
        };
    }
    // The read was entered, within LIMIT.
    [[nodiscard]] bool entered() const {
        return within_limit([this] { return in_call_.load(); });
    }
    void release() { released_.store(true); }

private:
    std::atomic<bool> in_call_{false};
    std::atomic<bool> released_{false};
};

// One device with input `button` (line 3), opened on the test HAL, and a
// helper's setup around it.
class HelperThreadTest : public ::testing::Test {
protected:
    void SetUp() override {
        HalCompiled compiled = compile_with(
            hal_, one_device("          - { name: button, address: { line: 3, "
                             "direction: input } }\n"));
        ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
        config_ = std::move(compiled.config);
        ASSERT_EQ(
            hal_.open_channel(config_.channels.at(0), OpenKind::START, state_),
            HalStatus::OK);
    }

    [[nodiscard]] HelperThread::Setup setup() {
        return HelperThread::Setup{.hal = &hal_,
                                   .channel = &config_.channels.at(0),
                                   .mailbox = &mailbox_,
                                   .clock = &clock_,
                                   .period = &period_,
                                   .index = 7};
    }
    [[nodiscard]] TestLines& lines() { return lines_; }
    [[nodiscard]] HelperMailbox& mailbox() { return mailbox_; }
    [[nodiscard]] HalChannelState* state() { return state_.get(); }

    // Posts a read.
    void post_read() {
        mailbox_.request().read = true;
        mailbox_.post(clock_.monotonic_ns());
    }

    // The result of the exchange in flight, within LIMIT; null past it.
    const HelperResult* answered() {
        const HelperResult* result = nullptr;
        (void)within_limit(
            [&] { return (result = mailbox_.take()) != nullptr; });
        return result;
    }

private:
    TestLines lines_;
    TestHal hal_{lines_};
    CompiledConfig config_;
    std::unique_ptr<HalChannelState> state_;
    SimClock clock_;
    ScanPeriod period_{PERIOD_NS};
    HelperMailbox mailbox_{1, 1};
};

TEST_F(HelperThreadTest, IdlesUntilItHasItsState) {
    HelperThread helper(setup());
    ASSERT_TRUE(helper.start().ok());
    post_read();
    ASSERT_TRUE(within_limit([&] { return helper.progress() >= 3; }));
    EXPECT_EQ(helper.served(), 0U);
    EXPECT_EQ(mailbox().take(), nullptr);
    helper.request_stop();
    helper.join();
}

TEST_F(HelperThreadTest, ServesARequestOnceItHasItsState) {
    lines().lines[3].level = true;
    HelperThread helper(setup());
    ASSERT_TRUE(helper.start().ok());
    helper.hand_over(state());
    post_read();
    const HelperResult* result = answered();
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->read.made);
    EXPECT_EQ(result->read.status, HalStatus::OK);
    EXPECT_EQ(result->sample_count, 1U);
    helper.request_stop();
    helper.join();
    EXPECT_EQ(helper.served(), 1U);
    // A test runner has no SCHED_FIFO for its scan, so neither has a helper.
    EXPECT_EQ(helper.realtime(), HelperRealtime::SCAN_NOT_REALTIME);
}

TEST_F(HelperThreadTest, IsTheNormalSchedulerWhateverItsCreators) {
    HelperThread helper(setup());
    bool started = false;
    pid_t thread = -1;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH, [&] {
        const std::vector<pid_t> before = scada::test::thread_ids();
        started = helper.start().ok();
        thread = scada::test::new_thread_id(before, scada::test::thread_ids());
    }));
    ASSERT_TRUE(started);
    ASSERT_GT(thread, 0);
    EXPECT_EQ(::sched_getscheduler(thread), SCHED_OTHER);
    EXPECT_EQ(helper.policy(), ThreadPolicy::NORMAL);
    ASSERT_TRUE(within_limit([&] { return helper.running(); }));
    EXPECT_EQ(thread_name(thread), "io.h7");
    helper.request_stop();
    helper.join();
}

TEST_F(HelperThreadTest, ASetupWithANullPartDoesNotStart) {
    HelperThread::Setup missing = setup();
    missing.mailbox = nullptr;
    HelperThread helper(missing);
    EXPECT_EQ(helper.start().code(), StatusCode::INVALID_ARGUMENT);
}

// 107-f1b-2 (D-359): a helper asked to stop ends at its cycle boundary,
// and says so to the main thread's bounded wait.
TEST_F(HelperThreadTest, AStoppedHelperSaysItHasEnded) {
    HelperThread helper(setup());
    ASSERT_TRUE(helper.start().ok());
    helper.hand_over(state());
    helper.request_stop();
    EXPECT_TRUE(helper.wait_ended(scada::monotonic_ns() + ONE_SECOND_NS));
    helper.join();
}

// A helper inside a call that does not return is not ended at the wait's
// deadline. Given up on (abandoned), it makes no further call and answers
// nothing once its call returns, then ends; the test lets the call return
// so that the thread is joined (no leak under the sanitizers).
TEST_F(HelperThreadTest, AnAbandonedHelperAnswersNothingAfterItsCall) {
    HeldRead held(lines());
    HelperThread helper(setup());
    ASSERT_TRUE(helper.start().ok());
    helper.hand_over(state());
    post_read();
    ASSERT_TRUE(held.entered());
    helper.request_stop();
    EXPECT_FALSE(helper.wait_ended(scada::monotonic_ns() + SHORT_WAIT_NS));
    EXPECT_EQ(mailbox().call_in_progress(),
              detail::HelperCallKind::READ_INPUTS);
    helper.abandon();
    held.release();
    EXPECT_TRUE(helper.wait_ended(scada::monotonic_ns() + ONE_SECOND_NS));
    helper.join();
    EXPECT_EQ(mailbox().take(), nullptr);  // no answer published
    EXPECT_EQ(helper.served(), 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver::test
