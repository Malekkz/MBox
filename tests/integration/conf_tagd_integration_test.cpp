// Conformance test 20 from configuration (issue #101, decision D-164): the
// real scada-tagd reads tag sets that the validation of libscada-conf built
// from trees and `tag_set_file` wrote, with a client process attached.
// A restart on a tree whose changes are outside the tag set reuses the
// generation, and the client is never seen down; a changed tag builds a new
// generation.
//
// scada-tagd and the client run as the user of the test. The tag database
// checks at attach that each process runs as the uid of its entry, so the
// uids of `tagd` and of the client are rewritten to that user, by one
// helper and the same way for every tree (`run_tagd_and_client_as`). The
// root test `ConfTagdUsers` runs the two as two users with no rewrite.

#include "conf_tagd_fixture.h"
#include "tagd_fixture.h"

#include "scada/conf/tag_set.h"
#include "scada/tag/tag_set.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using scada::conf::BuiltTagSet;
using namespace scada::test::conf_tagd;
namespace tagd = scada::test::tagd;

constexpr mode_t BASE_DIR_MODE = 02750;
// The heartbeat period of the client, in ms.
constexpr int CLIENT_PERIOD_MS = 50;

// The text of `before` with the uids of `after`'s processes put back: the
// same as `before` exactly when the rewrite changed nothing but uids.
std::string with_uids_of(const BuiltTagSet& before, const BuiltTagSet& after) {
    BuiltTagSet restored = after;
    for (scada::tag::ProcessDefinition& process : restored.tag_set.processes) {
        for (const scada::tag::ProcessDefinition& original :
             before.tag_set.processes) {
            if (original.name == process.name) {
                process.uid = original.uid;
            }
        }
    }
    return file_text(restored);
}

// The uid of `name` in `built`, or nothing.
std::optional<std::uint32_t> uid_of(const BuiltTagSet& built,
                                    std::string_view name) {
    for (const scada::tag::ProcessDefinition& process :
         built.tag_set.processes) {
        if (process.name == name) {
            return process.uid;
        }
    }
    return std::nullopt;
}

// The tag set of `tree` on the unit, with the rewrite of the uids, and a
// check that the rewrite changed the uids of `tagd` and the client and
// nothing else.
BuiltTagSet rewritten(Tree tree) {
    BuiltTagSet built = built_tag_set(tree, unit_users());
    const BuiltTagSet before = built;
    run_tagd_and_client_as(built, ::geteuid());
    EXPECT_EQ(uid_of(built, "tagd"), ::geteuid());
    EXPECT_EQ(uid_of(built, CLIENT), ::geteuid());
    EXPECT_EQ(with_uids_of(before, built), file_text(before));
    return built;
}

class ConfTagd : public RestartFromConfiguration {
protected:
    void SetUp() override {
        // Removed by a cleaner process even if the test binary is killed
        // (decision D-48).
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-conf-tagd-it-");
        if (!temp.has_value()) {
            FAIL() << "no temporary directory";
        }
        temp_.emplace(std::move(*temp));
        base_ = temp_->path() / "base";
        std::filesystem::create_directory(base_);
        ASSERT_EQ(::chmod(base_.c_str(), BASE_DIR_MODE), 0);
    }

    void TearDown() override { temp_.reset(); }

    [[nodiscard]] std::filesystem::path base() const override { return base_; }

    [[nodiscard]] std::filesystem::path tag_set_path() const override {
        return base_.parent_path() / "tag-set.json";
    }

    [[nodiscard]] std::optional<tagd::RunningTagd> tagd(
        std::chrono::milliseconds watchdog) const override {
        return tagd::ready_tagd(tag_set_path().string(), base_.string(),
                                watchdog);
    }

    [[nodiscard]] std::vector<std::string> client_command() const override {
        return tagd::command_from("SCADA_TAG_PEER_COMMAND",
                                  {base_.string(), std::string(CLIENT),
                                   std::to_string(CLIENT_PERIOD_MS)});
    }

private:
    std::optional<scada::test::TempDirectory> temp_;
    std::filesystem::path base_;
};

// Tree A2 changes a poll period, an alarm limit, a scale and a logging
// interval of A, and moves the point to another poll group. Its tag set is A's,
// before the rewrite and after it, and so is the hash of its file; a restart of
// scada-tagd on it reuses the generation, and the client stays up.
TEST_F(ConfTagd, Conformance20AnUnchangedTagSetFromConfigurationIsReused) {
    const BuiltTagSet plain_a = built_tag_set(Tree::A, unit_users());
    const BuiltTagSet plain_a2 = built_tag_set(Tree::A2, unit_users());
    EXPECT_EQ(file_text(plain_a), file_text(plain_a2));
    EXPECT_EQ(plain_a.config_hash, plain_a2.config_hash);

    const BuiltTagSet tree_a = rewritten(Tree::A);
    const BuiltTagSet tree_a2 = rewritten(Tree::A2);
    EXPECT_EQ(file_text(tree_a), file_text(tree_a2));
    EXPECT_EQ(hash_of_file(file_text(tree_a)),
              hash_of_file(file_text(tree_a2)));
    ASSERT_FALSE(HasFailure());

    FirstRun run = first_run(tree_a);
    if (!run.client.has_value()) {
        return;
    }
    restart_reuses(tree_a2, run);
    EXPECT_TRUE(tagd::stops_cleanly(*run.client));
}

// The inverse case: tree B adds a tag to A. With the same rewrite its file
// has another hash, and scada-tagd builds a new generation for it.
TEST_F(ConfTagd,
       Conformance20AChangedTagFromConfigurationBuildsANewGeneration) {
    const BuiltTagSet tree_a = rewritten(Tree::A);
    const BuiltTagSet tree_b = rewritten(Tree::B);
    EXPECT_NE(hash_of_file(file_text(tree_a)), hash_of_file(file_text(tree_b)));
    ASSERT_FALSE(HasFailure());

    FirstRun run = first_run(tree_a);
    if (!run.client.has_value()) {
        return;
    }
    restart_creates(tree_b);
    EXPECT_TRUE(tagd::stops_cleanly(*run.client));
}

}  // namespace
