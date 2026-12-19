// `scadactl config commit` without children (the review of slice 102d, Q3;
// decision D-210): what refuses it before any work, the kind of the apply
// and the processes not installed. The commit itself, with real children,
// is in validate_process_test.cpp.

#include "confctl_fixture.h"

#include "scada/confctl/commands.h"
#include "scada/confctl/commit.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/records.h"

#include "scada/common/fd.h"
#include "scada/common/status.h"

#include <errno.h>  // NOLINT(modernize-deprecated-headers): EDQUOT is POSIX, declared here and not by <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): posix_openpt, grantpt, unlockpt and ptsname_r are POSIX, declared here
#include <sys/types.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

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
                                        .comment = std::move(comment),
                                        .version = {},
                                        .limit = {},
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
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
    // Only spaces and tabs is no comment either (the review of PR 262).
    EXPECT_EQ(commit(true, " \t "), EXIT_REFUSED);
    EXPECT_NE(err().find("a commit needs a comment"), std::string::npos)
        << err();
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
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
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

// A full disk or quota refuses as RESOURCE_EXHAUSTED, EDQUOT as much as
// ENOSPC (the review of PR 262); another failure is IO_ERROR.
TEST(CommitDecision, AFullDiskIsResourceExhausted) {
    // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares EDQUOT in <errno.h>, included above
    constexpr int QUOTA = EDQUOT;
    for (const int error : {ENOSPC, QUOTA, ENOMEM, EMFILE, ENFILE}) {
        EXPECT_EQ(code_of_error(error), StatusCode::RESOURCE_EXHAUSTED)
            << error;
    }
    for (const int error : {EIO, EACCES, EROFS, 0}) {
        EXPECT_EQ(code_of_error(error), StatusCode::IO_ERROR) << error;
    }
}

TEST(CommitDecision, ABlankCommentIsNone) {
    EXPECT_TRUE(is_blank_comment(""));
    EXPECT_TRUE(is_blank_comment(" "));
    EXPECT_TRUE(is_blank_comment("\t \t"));
    EXPECT_FALSE(is_blank_comment(" a "));
    EXPECT_FALSE(is_blank_comment("ana"));
}

// A build for each of `protocols`.
// A build: 64 hexadecimal digits.
constexpr std::size_t BUILD_DIGITS = 64;

std::vector<confstore::CheckedBuild> builds_of(
    const std::vector<std::string>& protocols) {
    std::vector<confstore::CheckedBuild> out;
    out.reserve(protocols.size());
    for (const std::string& protocol : protocols) {
        out.push_back(
            {.protocol = protocol, .build = std::string(BUILD_DIGITS, 'a')});
    }
    return out;
}

// The processes of a tree with `io`, one driver and `tagd`.
std::vector<std::string> checked_processes() {
    return {"drv-modbus", "io", "tagd"};
}

// A protocol checked without the build of its checker refuses the commit
// (D-212), `io` as much as a driver; a process no check runs for needs
// none (the review of PR 262).
TEST(CommitDecision, EveryCheckedProtocolNeedsItsBuild) {
    EXPECT_TRUE(every_check_has_a_build(checked_processes(),
                                        builds_of({"io", "modbus"}))
                    .ok());
    EXPECT_TRUE(
        every_check_has_a_build(std::vector<std::string>{"tagd"}, builds_of({}))
            .ok());
}

TEST(CommitDecision, AMissingBuildIsInternal) {
    // `io`'s gap, a driver's, both, and another protocol's build standing
    // in for a missing one.
    for (const std::vector<std::string>& given :
         {std::vector<std::string>{"modbus"}, std::vector<std::string>{"io"},
          std::vector<std::string>{}, std::vector<std::string>{"io", "dnp3"}}) {
        SCOPED_TRACE(given.size());
        const Status status =
            every_check_has_a_build(checked_processes(), builds_of(given));
        EXPECT_EQ(status.code(), StatusCode::INTERNAL);
        EXPECT_NE(
            std::string_view(status.message()).find("nothing was committed"),
            std::string_view::npos);
    }
}

// The observer's restart limit is the tree's generation_change_limit
// (13.5), to whole milliseconds; a tree without expanded files keeps the
// observer's default.
TEST(CommitDecision, TheRestartLimitIsTheTrees) {
    EXPECT_EQ(restart_limit_of(std::int64_t{2'000'000'000}),
              std::chrono::milliseconds(2000));
    EXPECT_EQ(restart_limit_of(std::int64_t{60'000'000'000}),
              std::chrono::milliseconds(60'000));
    EXPECT_EQ(restart_limit_of(std::int64_t{1'500'999'999}),
              std::chrono::milliseconds(1500));
    EXPECT_FALSE(restart_limit_of(0).has_value());
}

// The terminal prompter on a real pseudo-terminal as descriptors 0 and 1
// (the review of PR 262): the question is written, one line is read, and
// a control byte or the time out is no answer.
class PtyPrompt : public ::testing::Test {
protected:
    void SetUp() override {
        master_ = Fd(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
        ASSERT_TRUE(master_.valid());
        const Fd terminal = open_terminal();
        ASSERT_TRUE(terminal.valid());
        saved_in_ = Fd(::dup(STDIN_FILENO));
        saved_out_ = Fd(::dup(STDOUT_FILENO));
        ASSERT_TRUE(saved_in_.valid());
        ASSERT_TRUE(saved_out_.valid());
        swapped_ = ::dup2(terminal.get(), STDIN_FILENO) == STDIN_FILENO &&
                   ::dup2(terminal.get(), STDOUT_FILENO) == STDOUT_FILENO;
        ASSERT_TRUE(swapped_);
    }
    void TearDown() override {
        if (swapped_) {
            static_cast<void>(::dup2(saved_in_.get(), STDIN_FILENO));
            static_cast<void>(::dup2(saved_out_.get(), STDOUT_FILENO));
        }
    }

    // Types `text` at the terminal.
    void type(std::string_view text) const {
        ASSERT_EQ(::write(master_.get(), text.data(), text.size()),
                  static_cast<ssize_t>(text.size()));
    }

    // What the terminal shows so far, the echo included.
    [[nodiscard]] std::string shown() const {
        std::string text;
        std::array<char, PATH_BYTES> chunk{};
        pollfd wanted{.fd = master_.get(), .events = POLLIN, .revents = 0};
        while (::poll(&wanted, 1, 0) == 1) {
            const ssize_t got =
                ::read(master_.get(), chunk.data(), chunk.size());
            if (got <= 0) {
                break;
            }
            text.append(chunk.data(), static_cast<std::size_t>(got));
        }
        return text;
    }

private:
    static constexpr std::size_t PATH_BYTES = 256;

    // The terminal side of `master_`, unlocked and opened; invalid if any
    // step fails.
    [[nodiscard]] Fd open_terminal() const {
        std::array<char, PATH_BYTES> name{};
        if (::grantpt(master_.get()) != 0 || ::unlockpt(master_.get()) != 0 ||
            ::ptsname_r(master_.get(), name.data(), name.size()) != 0) {
            return {};
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        return Fd(::open(name.data(), O_RDWR | O_NOCTTY | O_CLOEXEC));
    }

    Fd master_;
    Fd saved_in_;
    Fd saved_out_;
    bool swapped_ = false;
};

TEST_F(PtyPrompt, ALineIsTheAnswer) {
    Prompter& prompter = terminal_prompter();
    EXPECT_TRUE(prompter.interactive());
    type("yes\n");
    EXPECT_EQ(prompter.ask("Commit? [y/N] ", std::chrono::seconds(10)), "yes");
    EXPECT_NE(shown().find("Commit? [y/N] "), std::string::npos);
}

TEST_F(PtyPrompt, AControlByteIsNoAnswer) {
    type("y\x01\n");
    EXPECT_FALSE(terminal_prompter()
                     .ask("Commit? [y/N] ", std::chrono::seconds(10))
                     .has_value());
}

TEST_F(PtyPrompt, NoLineInTimeIsNoAnswer) {
    type("y");
    EXPECT_FALSE(terminal_prompter()
                     .ask("Commit? [y/N] ", std::chrono::milliseconds(100))
                     .has_value());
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
