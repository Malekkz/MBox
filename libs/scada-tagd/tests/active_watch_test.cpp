// The watch of the store's `active` link (configuration schemas 13.5;
// D-227), with the tests of libscada-driver's copy (D-222). inotify queues
// an event before the call that caused it returns, so each `take` right
// after a change sees it: nothing here waits.

#include "active_watch.h"

#include "scada/common/result.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

namespace scada::tagd {
namespace {

namespace fs = std::filesystem;

class ActiveWatchTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-active-watch-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        root_ = temp.value().path();
        store_ = root_ / "store";
        fs::create_directory(store_);
        temp_.emplace(std::move(temp).value());
    }

    // The directory that holds the store.
    [[nodiscard]] const fs::path& root() const { return root_; }
    // The store watched.
    [[nodiscard]] const fs::path& store() const { return store_; }

    // A file `name` in `dir`, written and closed.
    static void touch(const fs::path& dir, const std::string& name) {
        std::ofstream(dir / name) << "x";
    }

    // `active` made as the store makes it: a link written aside, then
    // renamed into place.
    void switch_active(const std::string& target) const {
        const fs::path aside = store_ / "active.new";
        fs::create_directory_symlink(target, aside);
        fs::rename(aside, store_ / "active");
    }

    // More files of other names made in the store than the inotify queue
    // holds: `max_queued_events` + 1, so that the queue overflows.
    [[nodiscard]] ::testing::AssertionResult overflow_queue() const {
        std::ifstream limit_file("/proc/sys/fs/inotify/max_queued_events");
        std::uint64_t limit = 0;
        limit_file >> limit;
        constexpr std::uint64_t MOST_FILES = 1'000'000;
        if (limit == 0 || limit >= MOST_FILES) {
            return ::testing::AssertionFailure()
                   << "a queue limit of " << limit << " cannot be tested";
        }
        for (std::uint64_t i = 0; i <= limit; ++i) {
            touch(store_, "f" + std::to_string(i));  // never `active`
        }
        return ::testing::AssertionSuccess();
    }

private:
    std::optional<scada::test::TempDirectory> temp_;
    fs::path root_;
    fs::path store_;
};

TEST_F(ActiveWatchTest, ARenameOfActiveIsALook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok()) << watch.status().message();
    EXPECT_GE(watch.value().fd(), 0);
    EXPECT_FALSE(watch.value().take().look);  // nothing yet
    switch_active("v1");
    const ActiveWatch::Taken taken = watch.value().take();
    EXPECT_TRUE(taken.look);
    EXPECT_GE(taken.events, 2U);  // the link made aside, then the rename
    EXPECT_FALSE(watch.value().take().look);  // drained
}

TEST_F(ActiveWatchTest, OtherNamesAreNoLook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    touch(store(), "current");
    touch(store(), "active.new");
    fs::create_directory(store() / "7");
    touch(store() / "7", "active");  // in a version, not the store
    const ActiveWatch::Taken taken = watch.value().take();
    EXPECT_FALSE(taken.look);
    EXPECT_EQ(taken.events, 3U);  // the three in the store itself
}

TEST_F(ActiveWatchTest, ABurstOfRenamesIsOneLook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    constexpr int RENAMES = 20;
    for (int version = 1; version <= RENAMES; ++version) {
        fs::remove(store() / "active.new");
        switch_active("v" + std::to_string(version));
    }
    const ActiveWatch::Taken taken = watch.value().take();
    EXPECT_TRUE(taken.look);
    EXPECT_GE(taken.events, 40U);
    EXPECT_FALSE(watch.value().take().look);
}

TEST_F(ActiveWatchTest, ActiveMadeInPlaceIsALook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    fs::create_directory_symlink("v1", store() / "active");
    EXPECT_TRUE(watch.value().take().look);
}

// The directory watched is the one opened: a store moved away and another
// made at its path is watched again there, and that is a look.
TEST_F(ActiveWatchTest, AStoreMovedIsWatchedAgainAtItsPath) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    fs::rename(store(), root() / "old");
    fs::create_directory(store());
    EXPECT_TRUE(watch.value().take().look);
    EXPECT_GE(watch.value().fd(), 0);
    // The old directory is no longer watched; the new one is.
    touch(root() / "old", "active");
    EXPECT_FALSE(watch.value().take().look);
    switch_active("v2");
    EXPECT_TRUE(watch.value().take().look);
    EXPECT_FALSE(watch.value().take().look);  // the old watch's end is quiet
}

// A store removed and not made again: one look, then no watch (the poll
// alone serves).
TEST_F(ActiveWatchTest, AStoreRemovedEndsTheWatchAfterOneLook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    fs::remove(store());
    EXPECT_TRUE(watch.value().take().look);
    EXPECT_EQ(watch.value().fd(), -1);
    EXPECT_FALSE(watch.value().take().look);
}

// More events than the queue holds: the overflow stands for the lost ones,
// `active` among them perhaps, so it is a look.
TEST_F(ActiveWatchTest, AnOverflowIsALook) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    ASSERT_TRUE(overflow_queue());
    const ActiveWatch::Taken taken = watch.value().take();
    EXPECT_TRUE(taken.look);
    EXPECT_GE(watch.value().fd(), 0);  // set up again, and working
    EXPECT_FALSE(watch.value().take().look);
    switch_active("v1");
    EXPECT_TRUE(watch.value().take().look);
}

// An overflow can hide that the store was moved away and made again (its
// IN_MOVE_SELF dropped with the queue full), so an overflow sets the watch
// up again at the path: the new store's `active` is then seen.
TEST_F(ActiveWatchTest, AnOverflowThatHidesAMovedStoreWatchesTheNewOne) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    ASSERT_TRUE(overflow_queue());
    fs::rename(store(), root() / "old");
    fs::create_directory(store());
    EXPECT_TRUE(watch.value().take().look);
    ASSERT_GE(watch.value().fd(), 0);
    switch_active("v1");
    EXPECT_TRUE(watch.value().take().look);
}

// The store moved away and made again only after the event was read: the
// watch cannot be set up again then and ends (fd -1); a new watch, as the
// next 5 s look opens, sees the store again (the committee on
// PR 274).
TEST_F(ActiveWatchTest, AStoreMadeAgainLateIsWatchedByANewWatch) {
    Result<ActiveWatch> watch = ActiveWatch::open(store().string());
    ASSERT_TRUE(watch.ok());
    fs::rename(store(), root() / "old");
    EXPECT_TRUE(watch.value().take().look);
    EXPECT_EQ(watch.value().fd(), -1);
    fs::create_directory(store());
    Result<ActiveWatch> again = ActiveWatch::open(store().string());
    ASSERT_TRUE(again.ok());
    switch_active("v2");
    EXPECT_TRUE(again.value().take().look);
}

TEST_F(ActiveWatchTest, AMissingStoreCannotBeWatched) {
    EXPECT_FALSE(ActiveWatch::open((store() / "absent").string()).ok());
    touch(store(), "plain");
    EXPECT_FALSE(ActiveWatch::open((store() / "plain").string()).ok());
}

TEST_F(ActiveWatchTest, NothingWatchedTakesNothing) {
    ActiveWatch none;
    EXPECT_EQ(none.fd(), -1);
    const ActiveWatch::Taken taken = none.take();
    EXPECT_FALSE(taken.look);
    EXPECT_EQ(taken.events, 0U);
}

}  // namespace
}  // namespace scada::tagd
