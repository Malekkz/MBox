// The store lock (configuration schemas 13.2, "one command at a time";
// decision D-195).

#include "scada/confstore/lock.h"

#include "scada/common/clock.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace scada::confstore {
namespace {

namespace fs = std::filesystem;
using std::chrono::milliseconds;

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr milliseconds SHORT_WAIT{50};
constexpr milliseconds LONG_WAIT{30'000};

class LockTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confstore-lock-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        lock_path_ = temp.value().path() / "lock";
        Result<Store> store = Store::open(temp.value().path().string());
        ASSERT_TRUE(store.ok());
        temp_.emplace(std::move(temp).value());
        store_.emplace(std::move(store).value());
    }

    [[nodiscard]] const Store& store() const {
        if (!store_.has_value()) {
            // SetUp failed, and has failed the test.
            std::abort();
        }
        return store_.value();
    }
    [[nodiscard]] const fs::path& lock_path() const { return lock_path_; }

private:
    std::optional<test::TempDirectory> temp_;
    std::optional<Store> store_;
    fs::path lock_path_;
};

TEST_F(LockTest, TheHolderIsRecorded) {
    EXPECT_EQ(read_lock_holder(store()).status().code(), StatusCode::NOT_FOUND);
    const Result<StoreLock> lock =
        StoreLock::acquire(store(), "scadactl config commit", milliseconds(0));
    ASSERT_TRUE(lock.ok());
    EXPECT_EQ(
        fs::status(lock_path()).permissions() & fs::perms::all,
        fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read)
        << "with a umask of 022 or 027";
    const Result<LockHolder> holder = read_lock_holder(store());
    ASSERT_TRUE(holder.ok());
    EXPECT_EQ(holder.value().pid, ::getpid());
    EXPECT_EQ(holder.value().command, "scadactl config commit");
}

TEST_F(LockTest, ASecondCommandWaitsItsBoundThenFails) {
    const Result<StoreLock> first =
        StoreLock::acquire(store(), "scada-conf --recover", milliseconds(0));
    ASSERT_TRUE(first.ok());
    const std::int64_t start = monotonic_ns();
    const Result<StoreLock> second =
        StoreLock::acquire(store(), "scadactl config stage", SHORT_WAIT);
    const std::int64_t waited = monotonic_ns() - start;
    EXPECT_EQ(second.status().code(), StatusCode::TIMEOUT);
    EXPECT_GE(waited, SHORT_WAIT.count() * NS_PER_MS);
    // The second command names the holder, and has not overwritten it.
    const Result<LockHolder> holder = read_lock_holder(store());
    ASSERT_TRUE(holder.ok());
    EXPECT_EQ(holder.value().command, "scada-conf --recover");
    EXPECT_EQ(
        StoreLock::acquire(store(), "scadactl config diff", milliseconds(0))
            .status()
            .code(),
        StatusCode::TIMEOUT);
}

TEST_F(LockTest, AReleasedLockIsTakenAndItsRecordCleared) {
    {
        const Result<StoreLock> first =
            StoreLock::acquire(store(), "first", milliseconds(0));
        ASSERT_TRUE(first.ok());
    }
    EXPECT_EQ(read_lock_holder(store()).status().code(), StatusCode::NOT_FOUND);
    const Result<StoreLock> second =
        StoreLock::acquire(store(), "second", milliseconds(0));
    ASSERT_TRUE(second.ok());
    const Result<LockHolder> holder = read_lock_holder(store());
    ASSERT_TRUE(holder.ok());
    EXPECT_EQ(holder.value().command, "second");
}

TEST_F(LockTest, AWaitingCommandGetsTheLockOnceReleased) {
    std::optional<Result<StoreLock>> first(
        StoreLock::acquire(store(), "first", milliseconds(0)));
    ASSERT_TRUE(first.has_value() && first.value().ok());
    std::optional<Result<StoreLock>> second;
    std::thread waiter([&] {
        second.emplace(StoreLock::acquire(store(), "second", LONG_WAIT));
    });
    first.reset();
    waiter.join();
    if (!second.has_value()) {
        GTEST_FAIL() << "the waiter did not return";
    }
    EXPECT_TRUE(second.value().ok());
}

TEST_F(LockTest, AMovedLockIsStillHeld) {
    Result<StoreLock> first =
        StoreLock::acquire(store(), "first", milliseconds(0));
    ASSERT_TRUE(first.ok());
    const StoreLock moved = std::move(first).value();
    EXPECT_EQ(
        StoreLock::acquire(store(), "second", milliseconds(0)).status().code(),
        StatusCode::TIMEOUT);
}

TEST_F(LockTest, TheCommandMustBeFreeText) {
    for (const std::string& command :
         {std::string(), std::string("two\nlines"),
          std::string(MAX_LOCK_COMMAND_BYTES + 1, 'c'), std::string("\xff")}) {
        EXPECT_EQ(StoreLock::acquire(store(), command, milliseconds(0))
                      .status()
                      .code(),
                  StatusCode::INVALID_ARGUMENT);
    }
    EXPECT_EQ(
        StoreLock::acquire(store(), "ok", milliseconds(-1)).status().code(),
        StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(StoreLock::acquire(store(),
                                   std::string(MAX_LOCK_COMMAND_BYTES, 'c'),
                                   milliseconds(0))
                    .ok());
}

TEST_F(LockTest, TheLockMustBeARegularFile) {
    fs::create_directory(lock_path());
    EXPECT_EQ(
        StoreLock::acquire(store(), "first", milliseconds(0)).status().code(),
        StatusCode::FAILED_PRECONDITION);
    fs::remove(lock_path());
    fs::create_symlink("elsewhere", lock_path());
    EXPECT_EQ(
        StoreLock::acquire(store(), "first", milliseconds(0)).status().code(),
        StatusCode::FAILED_PRECONDITION);
    EXPECT_FALSE(fs::exists(fs::path(lock_path()).parent_path() / "elsewhere"));
}

TEST_F(LockTest, ARecordOutsideItsFormatIsRefused) {
    for (const std::string& text :
         {std::string("pid 12"),
          std::string("{\"format\":\"scada-conf-lock\",\"format_version\":"
                      "\"1\",\"pid\":\"0\",\"command\":\"x\"}\n"),
          std::string("{\"format\":\"scada-conf-lock\",\"format_version\":"
                      "\"1\",\"pid\":\"12\",\"command\":\"\"}\n"),
          std::string("{\"format\":\"scada-conf-lock\",\"format_version\":"
                      "\"1\",\"pid\":\"12\"}\n")}) {
        std::ofstream(lock_path(), std::ios::trunc) << text;
        EXPECT_EQ(read_lock_holder(store()).status().code(),
                  StatusCode::DATA_CORRUPT)
            << text;
    }
}

}  // namespace
}  // namespace scada::confstore
