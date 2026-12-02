// `scadactl config commit` without children (the review of slice 102d, Q3;
// decision D-210): what refuses it before any work, the kind of the apply
// and the processes not installed. The commit itself, with real children,
// is in validate_process_test.cpp.

#include "confctl_fixture.h"

#include "scada/confctl/commands.h"
#include "scada/confctl/commit.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/records.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
namespace fs = std::filesystem;

class CommitCommand : public ConfctlFixture {
protected:
    // Runs `config commit` with `confirm`, `comment` and `json`: its exit
    // code; its output in `out()`, `err()`.
    int commit(bool confirm, std::optional<std::string> comment,
               bool json = false) {
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::COMMIT,
                                        .source = {},
                                        .json = json,
                                        .confirm = confirm,
                                        .comment = std::move(comment)},
                          context(), out_, err_);
    }

    // The store holds no version and no `.tmp`, and nothing was asked.
    void expect_untouched() {
        EXPECT_FALSE(fs::exists(store() / "versions") &&
                     !fs::is_empty(store() / "versions"));
        EXPECT_TRUE(prompter().questions().empty());
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

// Exit 2 before any work: no way to confirm or to take the comment, or
// --json without --confirm (the lead's ruling of 2026-12-02).
TEST_F(CommitCommand, WhatCannotBeAskedIsRefusedBeforeAnyWork) {
    EXPECT_EQ(commit(false, "ana: pump limits"), EXIT_REFUSED);
    EXPECT_NE(err().find("give --confirm"), std::string::npos) << err();
    EXPECT_EQ(commit(true, std::nullopt), EXIT_REFUSED);
    EXPECT_NE(err().find("give --comment"), std::string::npos) << err();
    EXPECT_EQ(commit(true, ""), EXIT_REFUSED);
    prompter().set_interactive(true);
    EXPECT_EQ(commit(false, "ana", /*json=*/true), EXIT_REFUSED);
    EXPECT_NE(out().find(R"("outcome":"failed")"), std::string::npos) << out();
    EXPECT_NE(err().find("--json needs --confirm"), std::string::npos) << err();
    EXPECT_EQ(commit(true, std::nullopt, /*json=*/true), EXIT_REFUSED);
    EXPECT_EQ(commit(true, ""), EXIT_REFUSED);
    expect_untouched();
}

TEST_F(CommitCommand, NotRootIsRefusedFirst) {
    context().credentials.real_uid = 1;
    EXPECT_EQ(commit(true, "ana"), EXIT_REFUSED);
    expect_untouched();
}

TEST_F(CommitCommand, NothingStagedIsNotCommitted) {
    EXPECT_EQ(commit(true, "ana"), EXIT_FAILED);
    EXPECT_NE(err().find("nothing is staged"), std::string::npos) << err();
    expect_untouched();
}

// No version number is used up by a commit that fails before its child:
// the `<n>.tmp` goes on every way out.
TEST_F(CommitCommand, AFailedValidationLeavesNoTemporaryVersion) {
    write_source(tree_a());
    std::ostringstream staged;
    ASSERT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                       .source = source().string(),
                                       .json = false,
                                       .confirm = false,
                                       .comment = {}},
                         context(), staged, staged),
              EXIT_OK)
        << staged.str();
    // The fixture's validation executable does not exist.
    EXPECT_EQ(commit(true, "ana"), EXIT_FAILED);
    EXPECT_TRUE(fs::is_empty(store() / "versions")) << err();
    EXPECT_TRUE(prompter().questions().empty());
}

TEST(CommitDecision, TheKindFollowsTheRunningGeneration) {
    const std::string hash(64, 'a');
    EXPECT_EQ(kind_of(hash, hash), confstore::ApplyKind::RELOAD);
    EXPECT_EQ(kind_of(std::string(64, 'b'), hash),
              confstore::ApplyKind::RESTART);
    EXPECT_EQ(kind_of(std::nullopt, hash), confstore::ApplyKind::RESTART);
}

// The processes of 12.2 this build does not ship, as the tag set has them;
// never `tagd`, never a protocol.
TEST(CommitDecision, TheNotInstalledAreThoseNotShipped) {
    const std::vector<std::string> tag_set = {"tagd", "io",      "drv-modbus",
                                              "hist", "control", "alarm",
                                              "cmd",  "api",     "audit"};
    EXPECT_EQ(not_installed_of(tag_set),
              (std::vector<std::string>{"alarm", "api", "audit", "cmd",
                                        "control", "hist"}));
    EXPECT_EQ(not_installed_of(std::vector<std::string>{"tagd", "io"}),
              std::vector<std::string>{});
}

TEST(CommitPrompt, OnlyYAndYesAgree) {
    EXPECT_TRUE(agrees("y"));
    EXPECT_TRUE(agrees("yes"));
    for (const char* answer : {"", "n", "Y", "YES", "yes ", " y", "ye", "no"}) {
        EXPECT_FALSE(agrees(answer)) << answer;
    }
}

}  // namespace
}  // namespace scada::confctl
