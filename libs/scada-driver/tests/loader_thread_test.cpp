// The loader thread (driver interface contract 10; the review of 8a-3, Q6):
// one load at a time, off the calling thread, its result taken once it is
// done, and the test's hold run on the loader thread.

#include "../src/loader_thread.h"

#include "scada/common/status.h"
#include "scada/driver/load.h"
#include "scada/test/scheduling.h"
#include "test_protocol.h"

#include <gtest/gtest.h>
#include <sched.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <sys/types.h>
#include <unistd.h>

namespace scada::driver::detail {
namespace {

constexpr std::chrono::seconds LIMIT{10};

constexpr std::string_view NOT_ENDED = "the load did not end";

// Takes the result of `loader`, waiting for it up to LIMIT; one whose
// reason is NOT_ENDED if it did not come.
LoadResult take_within(LoaderThread& loader) {
    const auto until = std::chrono::steady_clock::now() + LIMIT;
    while (std::chrono::steady_clock::now() < until) {
        std::optional<LoadResult> result = loader.take();
        if (result.has_value()) {
            return std::move(*result);
        }
        std::this_thread::yield();
    }
    LoadResult none;
    none.loaded.reason = std::string(NOT_ENDED);
    return none;
}

// A store that cannot be opened is a damaged load, not a crash, and the
// zone directory asked for is the one the start log names.
TEST(LoaderThread, AStoreThatCannotBeOpenedIsDamaged) {
    const test::TestProtocol protocol;
    LoaderThread loader;
    ASSERT_TRUE(loader
                    .begin(LoadRequest{.store_dir = "/nonexistent/store",
                                       .process = "drv-test",
                                       .config_hash = std::string(64, '1'),
                                       .zone_dir = "/zones",
                                       .protocol = &protocol,
                                       .hold = {},
                                       .open_hold = {},
                                       .fault = {}})
                    .ok());
    const LoadResult result = take_within(loader);
    EXPECT_EQ(result.loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_EQ(result.loaded.config_hash, std::string(64, '1'));
    EXPECT_NE(result.loaded.reason.find("cannot be opened"), std::string::npos)
        << result.loaded.reason;
    EXPECT_EQ(result.context.zone_directory, "/zones");
    EXPECT_FALSE(loader.busy());
    EXPECT_TRUE(loader.joined());
}

// While held, the load is busy, gives nothing and refuses a second begin;
// the hold runs on another thread than the caller's.
TEST(LoaderThread, OneLoadAtATimeAndNothingBeforeItEnds) {
    const test::TestProtocol protocol;
    std::mutex mutex;
    std::condition_variable released;
    bool let_go = false;
    std::promise<std::thread::id> held;
    std::future<std::thread::id> held_on = held.get_future();
    LoaderThread loader;
    ASSERT_TRUE(loader
                    .begin(LoadRequest{
                        .store_dir = "/nonexistent/store",
                        .process = "drv-test",
                        .config_hash = std::string(64, '1'),
                        .zone_dir = "/zones",
                        .protocol = &protocol,
                        .hold =
                            [&] {
                                held.set_value(std::this_thread::get_id());
                                std::unique_lock lock(mutex);
                                released.wait(lock, [&] { return let_go; });
                            },
                        .open_hold = {},
                        .fault = {}})
                    .ok());
    ASSERT_EQ(held_on.wait_for(LIMIT), std::future_status::ready);
    EXPECT_NE(held_on.get(), std::this_thread::get_id());
    EXPECT_TRUE(loader.busy());
    EXPECT_FALSE(loader.joined());
    EXPECT_FALSE(loader.take().has_value());
    EXPECT_EQ(loader.begin(LoadRequest{}).code(),
              StatusCode::FAILED_PRECONDITION);
    {
        const std::lock_guard lock(mutex);
        let_go = true;
    }
    released.notify_all();
    EXPECT_NE(take_within(loader).loaded.reason, NOT_ENDED);
    EXPECT_FALSE(loader.busy());
    EXPECT_FALSE(loader.take().has_value());
}

// One load through `loader` that ends damaged; the kernel's id of the
// thread it ran on, or nothing if it did not run or end so.
std::optional<pid_t> thread_of_a_load(LoaderThread& loader,
                                      const test::TestProtocol& protocol) {
    pid_t thread = 0;
    const Status begun =
        loader.begin(LoadRequest{.store_dir = "/nonexistent/store",
                                 .process = "drv-test",
                                 .config_hash = std::string(64, '1'),
                                 .zone_dir = "/zones",
                                 .protocol = &protocol,
                                 .hold = [&thread] { thread = ::gettid(); },
                                 .open_hold = {},
                                 .fault = {}});
    if (!begun.ok() ||
        take_within(loader).loaded.outcome != LoadOutcome::DAMAGED ||
        loader.busy() || !loader.joined()) {
        return std::nullopt;
    }
    return thread;
}

// Every load runs on the one loader thread, made at the first (#329,
// D-263): a thread of its own per load could be given another malloc arena
// each time. The kernel's thread id tells threads apart; a joined thread's
// std::thread::id can be given to the next one made (#324).
TEST(LoaderThread, EveryLoadRunsOnTheSameThread) {
    const test::TestProtocol protocol;
    LoaderThread loader;
    const std::optional<pid_t> first = thread_of_a_load(loader, protocol);
    ASSERT_TRUE(first.has_value());
    EXPECT_NE(first, std::optional<pid_t>(::gettid()));
    EXPECT_EQ(thread_of_a_load(loader, protocol), first);
    EXPECT_EQ(thread_of_a_load(loader, protocol), first);
}

// D-349: the loader thread runs under the normal scheduler whatever its
// creator's (std::jthread takes no attributes: its first statement puts
// it there). SCHED_BATCH stands for a creator's real-time policy.
TEST(LoaderThreadPolicy, IsTheNormalOneWhateverTheCreators) {
    const test::TestProtocol protocol;
    LoaderThread loader;
    std::atomic<int> seen{-1};
    bool begun = false;
    ASSERT_TRUE(scada::test::run_under(SCHED_BATCH, [&] {
        begun = loader
                    .begin(LoadRequest{
                        .store_dir = "/nonexistent/store",
                        .process = "drv-test",
                        .config_hash = std::string(64, '1'),
                        .zone_dir = "/zones",
                        .protocol = &protocol,
                        .hold = {},
                        .open_hold =
                            [&seen] { seen.store(::sched_getscheduler(0)); },
                        .fault = {}})
                    .ok();
    }));
    ASSERT_TRUE(begun);
    EXPECT_EQ(take_within(loader).loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_EQ(seen.load(), SCHED_OTHER);
}

}  // namespace
}  // namespace scada::driver::detail
