// Conformance test 20 from configuration with two real users (issue #101,
// decision D-164): scada-tagd runs as TAGD_UID and the client as
// CLIENT_UID, the uids the tag set built from the tree gives them, so no
// uid is rewritten. A restart on a tree whose changes are outside the tag
// set reuses the generation, and the client is never seen down.
//
// It must run as root to start the two as other users: the CTest label
// `root` keeps it out of the presets that run unprivileged, and the
// pipeline runs it with sudo (`ctest --preset root`). scada-test-as-user
// starts each; CTest gives scada-tagd's command, with TAGD_UID and its
// group, in SCADA_TAGD_AS_USER_COMMAND.

#include "conf_tagd_fixture.h"
#include "tagd_fixture.h"

#include "scada/conf/tag_set.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace {

using scada::conf::BuiltTagSet;
using namespace scada::test::conf_tagd;
namespace tagd = scada::test::tagd;

// The users of the test; neither needs to exist in the user database.
// TAGD_UID and DB_GID are also in SCADA_TAGD_AS_USER_COMMAND
// (tests/integration/CMakeLists.txt).
constexpr uid_t TAGD_UID = 65534;
constexpr gid_t DB_GID = 65534;  // the group of the database
constexpr uid_t CLIENT_UID = 65533;

constexpr mode_t BASE_DIR_MODE = 02750;
constexpr mode_t TRAVERSABLE = 0755;
constexpr int CLIENT_PERIOD_MS = 50;

uid_t owner_of(const std::filesystem::path& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 ? info.st_uid : 0;
}

// Creates `dir` with the owner and mode the platform gives /dev/shm/scada
// and the retain directory.
::testing::AssertionResult make_tagd_directory(
    const std::filesystem::path& dir) {
    if (::mkdir(dir.c_str(), TRAVERSABLE) != 0 ||
        ::chown(dir.c_str(), TAGD_UID, DB_GID) != 0 ||
        ::chmod(dir.c_str(), BASE_DIR_MODE) != 0) {
        return ::testing::AssertionFailure() << "cannot set up " << dir;
    }
    return ::testing::AssertionSuccess();
}

class ConfTagdUsers : public RestartFromConfiguration {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test starts processes as other users and must run as "
               "root: sudo ctest --preset root";
        std::string pattern = (std::filesystem::temp_directory_path() /
                               "scada-conf-tagd-users-XXXXXX")
                                  .string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        root_ = pattern;
        ASSERT_EQ(::chmod(root_.c_str(), TRAVERSABLE), 0);
        ASSERT_TRUE(make_tagd_directory(base()));
        ASSERT_TRUE(make_tagd_directory(root_ / "retain"));
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    [[nodiscard]] std::filesystem::path base() const override {
        return root_ / "base";
    }

    [[nodiscard]] std::filesystem::path tag_set_path() const override {
        return root_ / "tag-set.json";
    }

    [[nodiscard]] std::optional<tagd::RunningTagd> tagd(
        std::chrono::milliseconds watchdog) const override {
        return tagd::ready_tagd(tag_set_path().string(), base().string(),
                                watchdog, {}, "SCADA_TAGD_AS_USER_COMMAND");
    }

    // The client as CLIENT_UID in group DB_GID, with the uid of scada-tagd.
    [[nodiscard]] std::vector<std::string> client_command() const override {
        std::vector<std::string> command = tagd::command_from(
            "SCADA_TEST_AS_USER_COMMAND",
            {std::to_string(CLIENT_UID), std::to_string(DB_GID)});
        const std::vector<std::string> peer = tagd::command_from(
            "SCADA_TAG_PEER_COMMAND", {base().string(), std::string(CLIENT),
                                       std::to_string(CLIENT_PERIOD_MS),
                                       "tagd-uid=" + std::to_string(TAGD_UID)});
        command.insert(command.end(), peer.begin(), peer.end());
        return command;
    }

private:
    std::filesystem::path root_;
};

TEST_F(ConfTagdUsers, Conformance20TwoUsersAndAnUnchangedTagSetReuseIt) {
    const BuiltTagSet tree_a =
        built_tag_set(Tree::A, unit_users(TAGD_UID, CLIENT_UID));
    const BuiltTagSet tree_a2 =
        built_tag_set(Tree::A2, unit_users(TAGD_UID, CLIENT_UID));
    EXPECT_EQ(file_text(tree_a), file_text(tree_a2));
    EXPECT_EQ(hash_of_file(file_text(tree_a)),
              hash_of_file(file_text(tree_a2)));
    ASSERT_FALSE(HasFailure());

    FirstRun run = first_run(tree_a);
    if (!run.client.has_value()) {
        return;
    }
    // Two users indeed: the header is scada-tagd's, the region the
    // client's.
    EXPECT_EQ(owner_of(generation(1) / "header"), TAGD_UID);
    EXPECT_EQ(owner_of(client_region()), CLIENT_UID);
    restart_reuses(tree_a2, run);
    EXPECT_TRUE(tagd::stops_cleanly(*run.client));
}

}  // namespace
