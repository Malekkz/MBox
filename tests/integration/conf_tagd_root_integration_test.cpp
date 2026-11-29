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
// group, in SCADA_TAGD_AS_USER_COMMAND. The two users may not be able to
// reach the build tree (a runner's home directory is private), so the test
// runs copies of the executables in its own directory.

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
// 65534 is often `nobody` (and its group `nogroup`). The test only needs
// two uids no other process of the test uses, so that is harmless here; it
// is no uid for a real service user. TAGD_UID and DB_GID are also in
// SCADA_TAGD_AS_USER_COMMAND (tests/integration/CMakeLists.txt).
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

// `command` with each element that is an absolute path to a regular file
// replaced by a copy in `bin`, mode 0755, which any user can run; nothing
// if a copy fails.
std::optional<std::vector<std::string>> with_copies_in(
    const std::filesystem::path& bin, std::vector<std::string> command) {
    for (std::string& element : command) {
        const std::filesystem::path original(element);
        std::error_code error;
        if (!original.is_absolute() ||
            !std::filesystem::is_regular_file(original, error)) {
            continue;
        }
        const std::filesystem::path copy = bin / original.filename();
        std::filesystem::copy_file(
            original, copy, std::filesystem::copy_options::overwrite_existing,
            error);
        if (error || ::chmod(copy.c_str(), TRAVERSABLE) != 0) {
            return std::nullopt;
        }
        element = copy.string();
    }
    return command;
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
        ASSERT_TRUE(copy_commands(root_ / "bin"))
            << "cannot copy the executables to " << root_ / "bin";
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
        return tagd::ready_tagd_with(tagd_command_, tag_set_path().string(),
                                     base().string(), watchdog);
    }

    // The client as CLIENT_UID in group DB_GID, with the uid of scada-tagd.
    [[nodiscard]] std::vector<std::string> client_command() const override {
        std::vector<std::string> command = as_user_command_;
        command.insert(command.end(),
                       {std::to_string(CLIENT_UID), std::to_string(DB_GID)});
        command.insert(command.end(), peer_command_.begin(),
                       peer_command_.end());
        command.insert(command.end(), {base().string(), std::string(CLIENT),
                                       std::to_string(CLIENT_PERIOD_MS),
                                       "tagd-uid=" + std::to_string(TAGD_UID)});
        return command;
    }

private:
    // The commands of scada-tagd, scada-test-as-user and the peer, with
    // copies of their executables in `bin`; false if a copy failed.
    bool copy_commands(const std::filesystem::path& bin) {
        if (::mkdir(bin.c_str(), TRAVERSABLE) != 0) {
            return false;
        }
        const std::optional<std::vector<std::string>> tagd = with_copies_in(
            bin, tagd::command_from("SCADA_TAGD_AS_USER_COMMAND", {}));
        const std::optional<std::vector<std::string>> as_user = with_copies_in(
            bin, tagd::command_from("SCADA_TEST_AS_USER_COMMAND", {}));
        const std::optional<std::vector<std::string>> peer = with_copies_in(
            bin, tagd::command_from("SCADA_TAG_PEER_COMMAND", {}));
        if (!tagd || !as_user || !peer) {
            return false;
        }
        tagd_command_ = *tagd;
        as_user_command_ = *as_user;
        peer_command_ = *peer;
        return true;
    }

    std::filesystem::path root_;
    // The commands, with copies of the executables under root_.
    std::vector<std::string> tagd_command_;
    std::vector<std::string> as_user_command_;
    std::vector<std::string> peer_command_;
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
