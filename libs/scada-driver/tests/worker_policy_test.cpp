// The scheduling policy of a protocol channel's worker thread (#544,
// D-349): the normal scheduler whatever its creator's. Workers do I/O and
// allocate; driver interface contract 2.5 runs them under the normal
// scheduler. SCHED_BATCH stands for a creator's real-time policy: it needs
// no privilege.

#include "../src/worker.h"
#include "scada/common/thread_policy.h"
#include "scada/test/scheduling.h"
#include "sim_transport.h"

#include <gtest/gtest.h>
#include <sched.h>

#include <chrono>
#include <optional>
#include <thread>
#include <vector>

namespace scada::driver::test {
namespace {

constexpr std::chrono::seconds LIMIT{10};

// Stops `worker` and joins it once it has returned, within LIMIT.
bool stopped(detail::Worker& worker) {
    worker.request_stop();
    const auto until = std::chrono::steady_clock::now() + LIMIT;
    while (!worker.returned() && std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
    return worker.join_if_returned();
}

TEST(WorkerPolicy, IsTheNormalOneWhateverTheCreators) {
    SimClock clock;
    // No context and no owner: the thread writes nothing and waits for its
    // channel, which never comes, until the stop.
    detail::Worker worker(nullptr, std::nullopt, clock);
    bool started = false;
    pid_t thread = -1;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH, [&] {
        const std::vector<pid_t> before = scada::test::thread_ids();
        started = worker.start().ok();
        thread = scada::test::new_thread_id(before, scada::test::thread_ids());
    }));
    ASSERT_TRUE(started);
    ASSERT_GT(thread, 0);
    // Set at its creation: the thread's policy is what it is from the start.
    EXPECT_EQ(::sched_getscheduler(thread), SCHED_OTHER);
    EXPECT_EQ(worker.policy(), ThreadPolicy::NORMAL);
    EXPECT_TRUE(stopped(worker));
}

}  // namespace
}  // namespace scada::driver::test
