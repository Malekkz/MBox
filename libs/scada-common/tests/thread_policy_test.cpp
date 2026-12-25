// The scheduling policy of the threads that are not real-time (#544,
// D-349). SCHED_BATCH stands for a creator's real-time policy: it needs no
// privilege. SCHED_IDLE is the one a thread may not always leave.

#include "scada/common/thread_policy.h"
#include "log_capture.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/test/scheduling.h"
#include "scada/test/skip.h"

#include <gtest/gtest.h>
#include <linux/capability.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using scada::start_normal_thread;
using scada::ThreadPolicy;
using scada::use_normal_scheduler;
using scada::test::run_under;

// The stack of the threads these tests start.
constexpr std::size_t STACK_BYTES = std::size_t{256} * 1024;
// RLIMIT_NICE's value that lets a thread at nice 0 leave SCHED_IDLE
// (sched(7): the limit is 20 less the lowest nice value allowed).
constexpr rlim_t NICE_LIMIT_FOR_NICE_ZERO = 20;
constexpr unsigned CAPABILITY_BITS = 32;

// A thread body that records the policy it runs under.
void* record_policy(void* seen) {
    static_cast<std::atomic<int>*>(seen)->store(::sched_getscheduler(0),
                                                std::memory_order_release);
    return nullptr;
}

// The calling thread's effective capability words (pid 0: this thread).
bool capabilities(std::array<__user_cap_data_struct, 2>& data) {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    return ::syscall(SYS_capget, &header, data.data()) == 0;
}

bool holds_sys_nice() {
    std::array<__user_cap_data_struct, 2> data{};
    return capabilities(data) &&
           (data.at(CAP_SYS_NICE / CAPABILITY_BITS).effective &
            (1U << (CAP_SYS_NICE % CAPABILITY_BITS))) != 0;
}

// Drops CAP_SYS_NICE from the calling thread's effective set, so that the
// kernel's rule for leaving SCHED_IDLE holds for it even as root. Only this
// thread is changed: capabilities are per thread.
bool drop_sys_nice() {
    std::array<__user_cap_data_struct, 2> data{};
    if (!capabilities(data)) {
        return false;
    }
    data.at(CAP_SYS_NICE / CAPABILITY_BITS).effective &=
        ~(1U << (CAP_SYS_NICE % CAPABILITY_BITS));
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    return ::syscall(SYS_capset, &header, data.data()) == 0;
}

// Sets RLIMIT_NICE's soft limit for the test's life, and restores it.
class NiceLimit {
public:
    explicit NiceLimit(rlim_t soft) : ok_(lower(saved_, soft)) {}
    ~NiceLimit() {
        if (ok_) {
            (void)::setrlimit(RLIMIT_NICE, &saved_);
        }
    }
    NiceLimit(const NiceLimit&) = delete;
    NiceLimit& operator=(const NiceLimit&) = delete;
    NiceLimit(NiceLimit&&) = delete;
    NiceLimit& operator=(NiceLimit&&) = delete;

    [[nodiscard]] bool ok() const { return ok_; }

private:
    // Saves the limits in `saved` and sets the soft one to `soft`.
    static bool lower(rlimit& saved, rlim_t soft) {
        if (::getrlimit(RLIMIT_NICE, &saved) != 0 || soft > saved.rlim_max) {
            return false;
        }
        rlimit changed = saved;
        changed.rlim_cur = soft;
        return ::setrlimit(RLIMIT_NICE, &changed) == 0;
    }

    rlimit saved_{};
    bool ok_ = false;
};

// Starts a thread from the calling one and joins it: what it returned, and
// the policy the thread ran under (-1 if it did not run).
struct Started {
    bool ok = false;
    ThreadPolicy policy = ThreadPolicy::NORMAL;
    int seen = -1;
};

Started start_and_join() {
    std::atomic<int> seen{-1};
    pthread_t thread{};
    const auto started =
        start_normal_thread(thread, STACK_BYTES, &record_policy, &seen);
    Started result;
    if (started.ok()) {
        (void)::pthread_join(thread, nullptr);
        result.ok = true;
        result.policy = started.value();
        result.seen = seen.load(std::memory_order_acquire);
    }
    return result;
}

TEST(ThreadPolicy, ANormalThreadIsNormalWhateverItsCreators) {
    Started started;
    ASSERT_TRUE(run_under(SCHED_BATCH, [&] { started = start_and_join(); }));
    ASSERT_TRUE(started.ok);
    EXPECT_EQ(started.policy, ThreadPolicy::NORMAL);
    EXPECT_EQ(started.seen, SCHED_OTHER);
}

TEST(ThreadPolicy, AThreadPutsItselfUnderTheNormalScheduler) {
    int returned = -1;
    int seen = -1;
    ASSERT_TRUE(run_under(SCHED_BATCH, [&] {
        // A thread created with default attributes inherits SCHED_BATCH.
        std::thread inheriting([&] {
            returned = use_normal_scheduler();
            seen = ::sched_getscheduler(0);
        });
        inheriting.join();
    }));
    EXPECT_EQ(returned, 0);
    EXPECT_EQ(seen, SCHED_OTHER);
}

// Condition 1 of the plan's review: a creator that may not leave
// SCHED_IDLE still starts its threads, under SCHED_IDLE, and is told so.
TEST(ThreadPolicy, WhereSchedIdleCannotBeLeftTheThreadInheritsIt) {
    const NiceLimit limit(0);
    ASSERT_TRUE(limit.ok());
    Started started;
    int refused = 0;
    ASSERT_TRUE(run_under(SCHED_IDLE, [&] {
        if (!drop_sys_nice()) {
            return;
        }
        started = start_and_join();
        refused = use_normal_scheduler();
    }));
    ASSERT_TRUE(started.ok);
    EXPECT_EQ(started.policy, ThreadPolicy::INHERITED);
    EXPECT_EQ(started.seen, SCHED_IDLE);
    EXPECT_EQ(refused, EPERM);
}

// A service's main thread after `use_normal_scheduler()` (#545, D-360):
// under SCHED_OTHER nothing is kept, so no record.
TEST(KeptSchedulerPolicy, NoneUnderTheNormalScheduler) {
    std::optional<int> kept = SCHED_FIFO;
    std::thread normal([&] {
        ASSERT_EQ(use_normal_scheduler(), 0);
        kept = scada::kept_scheduler_policy();
    });
    normal.join();
    EXPECT_EQ(kept, std::nullopt);
}

// A thread left under another policy says which (the false side of the
// inference: here the call was never made, so nothing was refused, and
// the helper still only reports the policy it finds).
TEST(KeptSchedulerPolicy, AnotherPolicyIsNamed) {
    std::optional<int> kept;
    ASSERT_TRUE(
        run_under(SCHED_BATCH, [&] { kept = scada::kept_scheduler_policy(); }));
    ASSERT_EQ(kept, std::optional<int>{SCHED_BATCH});
    EXPECT_EQ(scada::scheduler_name(kept.value_or(-1)), "SCHED_BATCH");
}

// The refusal the record is for: SCHED_IDLE that may not be left.
TEST(KeptSchedulerPolicy, ARefusedLeaveOfSchedIdleIsKept) {
    const NiceLimit limit(0);
    ASSERT_TRUE(limit.ok());
    std::optional<int> kept;
    int refused = 0;
    ASSERT_TRUE(run_under(SCHED_IDLE, [&] {
        if (!drop_sys_nice()) {
            return;
        }
        refused = use_normal_scheduler();
        kept = scada::kept_scheduler_policy();
    }));
    EXPECT_EQ(refused, EPERM);
    ASSERT_EQ(kept, std::optional<int>{SCHED_IDLE});
    EXPECT_EQ(scada::scheduler_name(kept.value_or(-1)), "SCHED_IDLE");
}

// SCHED_RESET_ON_FORK, which the kernel ORs into a thread's policy (an
// rtkit-style launcher sets it), is not a policy: a normal thread that
// carries it keeps nothing (the review of PR 569, D-360's amendment).
TEST(KeptSchedulerPolicy, TheResetOnForkFlagIsNotAPolicy) {
    int set = -1;
    std::optional<int> kept = SCHED_FIFO;
    bool resets = false;
    std::thread normal([&] {
        const sched_param none{};
        set = ::sched_setscheduler(0, SCHED_OTHER | SCHED_RESET_ON_FORK, &none);
        kept = scada::kept_scheduler_policy();
        resets = scada::resets_on_fork();
    });
    normal.join();
    ASSERT_EQ(set, 0);
    EXPECT_EQ(kept, std::nullopt);
    EXPECT_TRUE(resets);
}

// One record, `test-kept`, whose REASON names SCHED_BATCH and the flag.
::testing::AssertionResult one_record_naming_the_flag(
    const std::vector<std::string>& records) {
    constexpr std::string_view REASON =
        "REASON=the normal scheduler was refused: SCHED_BATCH (reset on fork) "
        "may not be left";
    if (records.size() != 1 ||
        records.front().find("MESSAGE_ID=test-kept") == std::string::npos ||
        records.front().find(REASON) == std::string::npos) {
        ::testing::AssertionResult failed = ::testing::AssertionFailure();
        for (const std::string& record : records) {
            failed << record << "\n";
        }
        return failed;
    }
    return ::testing::AssertionSuccess();
}

// The policy is the kernel's: one set with sched_setscheduler after
// pthread_setschedparam, which leaves glibc's cached copy stale, is read as
// it is. With the flag, the record names it.
TEST(KeptSchedulerPolicy, ThePolicyIsTheKernelsAndTheRecordNamesTheFlag) {
    scada::log_test::Capture capture;
    scada::Result<scada::Logger> logger = scada::log_test::make_logger(capture);
    ASSERT_TRUE(logger.ok());
    int set = -1;
    std::optional<int> kept;
    std::thread batch([&] {
        const sched_param none{};
        // glibc's copy: SCHED_OTHER.
        (void)::pthread_setschedparam(::pthread_self(), SCHED_OTHER, &none);
        set = ::sched_setscheduler(0, SCHED_BATCH | SCHED_RESET_ON_FORK, &none);
        kept = scada::kept_scheduler_policy();
        scada::record_kept_scheduler_policy(logger.value(), "test-kept");
    });
    batch.join();
    ASSERT_EQ(set, 0);
    EXPECT_EQ(kept, std::optional<int>{SCHED_BATCH});
    ASSERT_TRUE(logger.value().flush(std::chrono::seconds(5)).ok());
    EXPECT_TRUE(one_record_naming_the_flag(capture.snapshot()));
}

TEST(KeptSchedulerPolicy, EachPolicyHasItsName) {
    EXPECT_EQ(scada::scheduler_name(SCHED_OTHER), "SCHED_OTHER");
    EXPECT_EQ(scada::scheduler_name(SCHED_FIFO), "SCHED_FIFO");
    EXPECT_EQ(scada::scheduler_name(SCHED_RR), "SCHED_RR");
    EXPECT_EQ(scada::scheduler_name(-1), "unknown");
}

// Its own suite and program: skipped (77) where neither CAP_SYS_NICE nor
// RLIMIT_NICE's hard limit lets a thread at nice 0 leave SCHED_IDLE.
class ThreadPolicyLeavingIdle : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        rlimit limit{};
        // No limit (RLIM_INFINITY) is the largest value, so it is room too.
        const bool room = ::getrlimit(RLIMIT_NICE, &limit) == 0 &&
                          limit.rlim_max >= NICE_LIMIT_FOR_NICE_ZERO;
        scada::test::skip_program_if(
            !holds_sys_nice() && !room,
            "leaving SCHED_IDLE needs CAP_SYS_NICE or RLIMIT_NICE of 20");
    }
};

TEST_F(ThreadPolicyLeavingIdle, WhereSchedIdleCanBeLeftTheThreadIsNormal) {
    rlimit limit{};
    ASSERT_EQ(::getrlimit(RLIMIT_NICE, &limit), 0);
    const NiceLimit room(limit.rlim_max);
    ASSERT_TRUE(room.ok());
    Started started;
    ASSERT_TRUE(run_under(SCHED_IDLE, [&] { started = start_and_join(); }));
    ASSERT_TRUE(started.ok);
    EXPECT_EQ(started.policy, ThreadPolicy::NORMAL);
    EXPECT_EQ(started.seen, SCHED_OTHER);
}

}  // namespace
