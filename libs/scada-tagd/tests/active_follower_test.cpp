// Tests of how scada-tagd follows `active` (configuration schemas 13.5;
// decision D-227): which version a look gives, that the 5 s look finds a
// change without an event and never repeats one, and that a version is read
// through the directory opened once.

#include "active_follower.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::tagd {
namespace {

namespace fs = std::filesystem;
using confstore::Meta;
using confstore::Version;
using confstore::VersionNumber;

constexpr std::string_view HASH_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view HASH_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
// A `config_id` whose first 16 digits are 0123456789abcdef.
constexpr std::string_view SOME_ID =
    "0123456789abcdef0000000000000000000000000000000000000000000000ff";
constexpr std::uint64_t SOME_ID_TAG = 0x0123456789abcdefULL;
constexpr std::int64_t SOME_TIME_MS = 1000;
constexpr std::int64_t START_NS = 1'000'000'000;
// Within the 5 s, and past them.
constexpr std::int64_t SOON_NS = START_NS + 1'000'000;
constexpr std::int64_t AFTER_LOOK_NS = START_NS + ACTIVE_LOOK_PERIOD_NS;
constexpr std::size_t READ_BOUND = 64;

Meta meta_of(VersionNumber number, std::string_view config_hash,
             std::string_view config_id) {
    Meta meta;
    meta.version = number;
    meta.author = {0, "root"};
    meta.time_ms = SOME_TIME_MS;
    meta.config_id = std::string(config_id);
    meta.config_hash = std::string(config_hash);
    meta.expanded_format = "1";
    return meta;
}

void write_text(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    ASSERT_TRUE(out.good()) << path;
}

class Follow : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-tagd-follow-");
        ASSERT_TRUE(temp.has_value());
        if (!temp) {
            return;
        }
        root_ = temp->path();
        temp_.emplace(std::move(*temp));
        fs::create_directory(root_ / "versions");
    }

    [[nodiscard]] const fs::path& root() const { return root_; }

    // `versions/<n>` with its meta.json and a tag-set.json that names it.
    void add_version(VersionNumber number,
                     std::string_view config_hash = HASH_A) {
        const fs::path dir =
            root_ / "versions" / confstore::version_name(number);
        fs::create_directory(dir);
        const Result<std::string> meta =
            confstore::write_meta(meta_of(number, config_hash, SOME_ID));
        ASSERT_TRUE(meta.ok());
        write_text(dir / "meta.json", meta.value());
        write_text(dir / "tag-set.json",
                   "tag set " + confstore::version_name(number));
    }

    // Switches `active` as scada-conf does: a new link renamed over it.
    void set_active(std::string_view target) {
        const fs::path temporary = root_ / "active.tmp";
        fs::create_symlink(target, temporary);
        fs::rename(temporary, root_ / "active");
    }
    void set_active(VersionNumber number) {
        set_active(confstore::link_target(number));
    }

    [[nodiscard]] ActiveFollower follower(
        FollowWatch watch = FollowWatch::WATCH) const {
        std::string watch_detail;
        Result<ActiveFollower> opened =
            ActiveFollower::open(root_.string(), watch_detail, watch);
        EXPECT_TRUE(opened.ok()) << opened.status().message();
        if (watch == FollowWatch::WATCH) {
            EXPECT_TRUE(opened.value().watching()) << watch_detail;
        }
        return std::move(opened).value();
    }

    // The number of the version a poll at `now_ns` gives; nothing if it
    // gives none. A failed poll fails the test.
    static std::optional<VersionNumber> polled(ActiveFollower& follow,
                                               std::int64_t now_ns) {
        std::string detail;
        Result<std::optional<Version>> seen = follow.poll(now_ns, detail);
        EXPECT_TRUE(seen.ok()) << detail;
        if (!seen.ok()) {
            return std::nullopt;
        }
        const std::optional<Version>& found = seen.value();
        if (!found.has_value()) {
            return std::nullopt;
        }
        return found->number;
    }

private:
    std::optional<test::TempDirectory> temp_;
    fs::path root_;
};

TEST(ConfigIdTag, IsTheFirstSixteenDigits) {
    EXPECT_EQ(config_id_tag(SOME_ID), SOME_ID_TAG);
    EXPECT_EQ(config_id_tag(std::string(64, 'f')), ~std::uint64_t{0});
}

TEST(ConfigIdTag, IsNothingForATextThatIsNoDigest) {
    EXPECT_EQ(config_id_tag(""), std::nullopt);
    EXPECT_EQ(config_id_tag(SOME_ID.substr(1)), std::nullopt);
    std::string upper(SOME_ID);
    upper.at(SOME_ID.find('a')) = 'A';
    EXPECT_EQ(config_id_tag(upper), std::nullopt);
    // A bad digit past the first sixteen still makes it no digest.
    std::string late(SOME_ID);
    late.back() = 'g';
    EXPECT_EQ(config_id_tag(late), std::nullopt);
}

TEST(DecideChange, TheSameHashIsAReloadWithTheVersionsId) {
    const ActiveDecision decision =
        decide_change(meta_of(2, HASH_A, SOME_ID), HASH_A);
    EXPECT_EQ(decision.change, ActiveChange::RELOAD);
    EXPECT_EQ(decision.config_id, SOME_ID_TAG);
}

TEST(DecideChange, AnotherHashIsAGenerationChange) {
    EXPECT_EQ(decide_change(meta_of(2, HASH_B, SOME_ID), HASH_A).change,
              ActiveChange::GENERATION_CHANGE);
}

TEST(DecideChange, ABadIdWritesNothing) {
    EXPECT_EQ(decide_change(meta_of(2, HASH_A, "x"), HASH_A).change,
              ActiveChange::BAD_CONFIG_ID);
}

TEST_F(Follow, NoActiveYetGivesNothingUntilOneAppears) {
    add_version(1);
    ActiveFollower follow = follower();
    EXPECT_EQ(polled(follow, START_NS), std::nullopt);
    set_active(1);
    // The rename is an event: looked at in the next round, not after 5 s.
    EXPECT_EQ(polled(follow, SOON_NS), 1U);
}

TEST_F(Follow, AHandledVersionIsNotGivenAgainByAnEventOrTheLook) {
    add_version(1);
    add_version(2);
    set_active(1);
    ActiveFollower follow = follower();
    EXPECT_EQ(polled(follow, START_NS), 1U);
    follow.handled(1);
    EXPECT_EQ(polled(follow, SOON_NS), std::nullopt);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS), std::nullopt);
    // The same link renamed in again: an event, and still the same one.
    set_active(1);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS + 1), std::nullopt);
    set_active(2);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS + 2), 2U);
    EXPECT_EQ(follow.last_handled(), 1U);
}

TEST_F(Follow, AVersionNotMarkedHandledIsGivenAgain) {
    add_version(1);
    set_active(1);
    ActiveFollower follow = follower();
    EXPECT_EQ(polled(follow, START_NS), 1U);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS), 1U);
}

TEST_F(Follow, TheLookFindsAChangeThatNoEventReported) {
    add_version(1);
    add_version(2);
    set_active(1);
    ActiveFollower follow = follower(FollowWatch::NO_WATCH);
    EXPECT_FALSE(follow.watching());
    EXPECT_EQ(polled(follow, START_NS), 1U);
    follow.handled(1);
    set_active(2);
    // Without an event, nothing before the 5 s are up, and then the change.
    EXPECT_EQ(polled(follow, SOON_NS), std::nullopt);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS), 2U);
}

TEST_F(Follow, AVersionIsReadThroughTheDirectoryOpenedOnce) {
    add_version(1);
    add_version(2);
    set_active(1);
    ActiveFollower follow = follower();
    std::string detail;
    Result<std::optional<Version>> seen = follow.poll(START_NS, detail);
    ASSERT_TRUE(seen.ok()) << detail;
    const std::optional<Version>& found = seen.value();
    ASSERT_TRUE(found.has_value());
    if (!found) {
        return;
    }
    // A switch between reading meta.json and tag-set.json cannot mix them.
    set_active(2);
    const Result<std::string> tag_set =
        confstore::read_file_at(found->dir.get(), "tag-set.json", READ_BOUND);
    ASSERT_TRUE(tag_set.ok());
    EXPECT_EQ(tag_set.value(), "tag set 1");
    EXPECT_EQ(found->meta.version, 1U);
}

TEST_F(Follow, ADamagedLinkIsAnErrorAndTheNextLookTriesAgain) {
    add_version(1);
    set_active("elsewhere");
    ActiveFollower follow = follower();
    std::string detail;
    const Result<std::optional<Version>> seen = follow.poll(START_NS, detail);
    EXPECT_EQ(seen.status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_NE(detail.find("active"), std::string::npos) << detail;
    set_active(1);
    EXPECT_EQ(polled(follow, SOON_NS), 1U);
}

TEST_F(Follow, AVersionWithADamagedMetaIsAnErrorNamingIt) {
    add_version(1);
    write_text(root() / "versions" / "1" / "meta.json", "{}");
    set_active(1);
    ActiveFollower follow = follower();
    std::string detail;
    const Result<std::optional<Version>> seen = follow.poll(START_NS, detail);
    EXPECT_EQ(seen.status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(detail.rfind("1: ", 0), 0U) << detail;
}

TEST_F(Follow, AVersionGoneByTheTimeItIsOpenedGivesNothing) {
    set_active(1);  // names a version that is not there
    ActiveFollower follow = follower();
    EXPECT_EQ(polled(follow, START_NS), std::nullopt);
}

// A watch that ends and cannot be set up again (the store moved away when
// the event is read) is set up again at the next 5 s look, which also
// finds what changed meanwhile; from then on an event is seen at once
// (D-227, the committee on PR 310).
TEST_F(Follow, ALostWatchIsSetUpAgainAtTheNextLook) {
    add_version(1);
    add_version(2);
    set_active(1);
    ActiveFollower follow = follower();
    EXPECT_EQ(polled(follow, START_NS), 1U);
    follow.handled(1);
    EXPECT_EQ(follow.take_watch_news(), WatchNews::NONE);

    const fs::path moved = root().string() + ".moved";
    fs::rename(root(), moved);
    EXPECT_EQ(polled(follow, SOON_NS), std::nullopt);
    EXPECT_FALSE(follow.watching());
    EXPECT_EQ(follow.take_watch_news(), WatchNews::LOST);
    fs::rename(moved, root());

    // No watch: a change waits for the look.
    set_active(2);
    EXPECT_EQ(polled(follow, SOON_NS + 1), std::nullopt);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS), 2U);
    EXPECT_TRUE(follow.watching());
    EXPECT_EQ(follow.take_watch_news(), WatchNews::RESTORED);
    EXPECT_EQ(follow.take_watch_news(), WatchNews::NONE);
    follow.handled(2);

    // Watched again: the next change is seen before the next look.
    set_active(1);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS + 1), 1U);
}

// A follower without a watch (NO_WATCH) never sets one up.
TEST_F(Follow, NoWatchStaysWithoutAWatch) {
    add_version(1);
    set_active(1);
    ActiveFollower follow = follower(FollowWatch::NO_WATCH);
    EXPECT_EQ(polled(follow, START_NS), 1U);
    EXPECT_EQ(polled(follow, AFTER_LOOK_NS), 1U);
    EXPECT_FALSE(follow.watching());
    EXPECT_EQ(follow.take_watch_news(), WatchNews::NONE);
}

TEST_F(Follow, AMissingStoreIsAnError) {
    std::string watch_detail;
    const Result<ActiveFollower> opened =
        ActiveFollower::open((root() / "missing").string(), watch_detail);
    EXPECT_EQ(opened.status().code(), StatusCode::NOT_FOUND);
}

}  // namespace
}  // namespace scada::tagd
