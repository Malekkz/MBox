// `scadactl config validate` with real children (configuration schemas 13.1;
// decision D-208): the staged tree validated by `scada-conf
// --validate-child` and checked by the test checker as each protocol's
// driver, nothing written in the store. As root the children run as nobody;
// otherwise as the caller (13.1, "A test build"). Not in a sanitizer build.
// Invented names only.

#include "confctl_fixture.h"
#include "expand_cases.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/observe.h"
#include "scada/confctl/boot.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_at;
namespace fs = std::filesystem;

fs::path from_environment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv(name);
    return path == nullptr ? fs::path() : fs::path(path);
}

// The test build's lock is left as it is (unlinking a lock another process
// may be about to take would let two hold it at once; the review of #245);
// its fallback directory goes at the end of the tests if it is then empty,
// never $XDG_RUNTIME_DIR.
class LockRemover {
public:
    explicit LockRemover(std::string path) : path_(std::move(path)) {}
    ~LockRemover() {
        std::error_code error;
        if (path_.parent_path().filename().string().starts_with(
                "scada-check-")) {
            fs::remove(path_.parent_path(), error);
        }
    }
    LockRemover(const LockRemover&) = delete;
    LockRemover& operator=(const LockRemover&) = delete;
    LockRemover(LockRemover&&) = delete;
    LockRemover& operator=(LockRemover&&) = delete;

private:
    fs::path path_;
};

// valid_tree() with each channel, and its file, named for what the test
// checker is to do on it.
conf::Files tree_checked_as(const std::string& modbus_mode,
                            const std::string& io_mode) {
    // Channel names differ across the tree; the checker reads the mode up
    // to the `_`.
    const auto renamed = [](conf::Files& files, const std::string& path,
                            std::string_view old_name,
                            const std::string& channel,
                            const std::string& directory) {
        std::string text = files.at(path);
        const std::string old_key = "name: " + std::string(old_name);
        text.replace(text.find(old_key), old_key.size(), "name: " + channel);
        files.erase(path);
        files.emplace(directory + channel + ".yaml", text);
    };
    conf::Files files = conf::valid_tree();
    renamed(files, "drivers/modbus/line1.yaml", "line1", modbus_mode + "_rtu",
            "drivers/modbus/");
    renamed(files, "drivers/io/local.yaml", "local", io_mode + "_io",
            "drivers/io/");
    return files;
}

class ValidateProcess : public ConfctlFixture {
protected:
    void SetUp() override {
        ConfctlFixture::SetUp();
        const fs::path base = store().parent_path();
        // The check user reaches the executables, as it does the install
        // tree; copies, since it may not enter the build tree.
        fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                                  fs::perms::group_exec |
                                  fs::perms::others_read |
                                  fs::perms::others_exec);
        fs::create_directories(base / "bin");
        fs::copy_file(from_environment("SCADA_CONF_EXECUTABLE"),
                      base / "bin" / "scada-conf");
        fs::copy_file(from_environment("SCADA_CONF_TEST_CHECKER"),
                      base / "bin" / "scada-drv-modbus");
        fs::copy_file(from_environment("SCADA_CONF_TEST_CHECKER"),
                      base / "bin" / "scada-io");
        context().validation_executable = base / "bin" / "scada-conf";
        context().driver_dir = base / "bin";
        const Result<std::string> lock = confchild::test_build_lock_file();
        ASSERT_TRUE(lock.ok());
        context().host_lock = lock.value();
        static const LockRemover REMOVER(lock.value());
        context().host_lock_wait = confchild::DEFAULT_LOCK_WAIT;
        context().users = &lookup_;
        context().check_users = &directory_;
        // As root the children are nobody, who reads `staging/` by its group.
        if (::geteuid() == 0) {
            context().staging_group = conf::NOBODY_GID;
        }
    }

    // Stages `files`, then validates: the exit code of validate, its output
    // in `out_`.
    int stage_and_validate(const conf::Files& files) {
        write_source(
            std::map<std::string, std::string>(files.begin(), files.end()));
        std::ostringstream staged;
        std::ostringstream staged_err;
        EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                           .source = source().string(),
                                           .json = false,
                                           .confirm = false,
                                           .comment = {}},
                             context(), staged, staged_err),
                  EXIT_OK)
            << staged.str() << staged_err.str();
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                        .source = {},
                                        .json = false,
                                        .confirm = false,
                                        .comment = {}},
                          context(), out_, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // What the store holds besides `lock` and `staging/`.
    [[nodiscard]] std::map<std::string, std::string> written() const {
        std::map<std::string, std::string> left;
        for (const fs::directory_entry& entry :
             fs::directory_iterator(store())) {
            const std::string name = entry.path().filename().string();
            if (name == "lock" || name == "staging") {
                continue;
            }
            if (name == "check" && fs::is_empty(entry.path())) {
                continue;
            }
            left.emplace(name, "");
        }
        return left;
    }

private:
    conf::FixedUidLookup lookup_{conf::unit_users()};
    conf::NobodyDirectory directory_;
    std::ostringstream out_;
    std::ostringstream err_;
};

TEST_F(ValidateProcess, AnAcceptedTreeWritesNothing) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_validate(files), EXIT_OK) << out() << err();
    // The warnings, then the verdict.
    EXPECT_NE(out().find("warning CW-712"), std::string::npos) << out();
    EXPECT_NE(out().find("\naccepted: config_id "), std::string::npos) << out();
    EXPECT_NE(out().find(", 2 warnings\n"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
    EXPECT_EQ(tree_at(staging()).size(), files.size());
}

// Stage 7 runs on the files the child wrote: a check's refusal refuses the
// tree.
TEST_F(ValidateProcess, ACheckThatRefusesRefusesTheTree) {
    ASSERT_EQ(stage_and_validate(tree_checked_as("refuse", "accept")),
              EXIT_FAILED)
        << out() << err();
    EXPECT_NE(out().find("error CF-650: no block plan for this channel"),
              std::string::npos)
        << out();
    EXPECT_NE(out().find("refused: 1 errors"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
}

// On the unit a driver that is not installed is CF-1012: a commit always
// runs stage 7.
TEST_F(ValidateProcess, ADriverThatIsNotInstalledIsCf1012) {
    fs::remove(context().driver_dir / "scada-io");
    ASSERT_EQ(stage_and_validate(tree_checked_as("accept", "accept")),
              EXIT_FAILED)
        << out() << err();
    EXPECT_NE(out().find("error CF-1012: protocol io: the check could not run"),
              std::string::npos)
        << out();
}

// A tree validation refuses is not checked.
TEST_F(ValidateProcess, ARefusedTreeIsNotChecked) {
    conf::Files files = tree_checked_as("crash", "crash");
    files.at("outputs/ps1.yaml") += "  - { name: ps1.x }\n";
    ASSERT_EQ(stage_and_validate(files), EXIT_FAILED) << out() << err();
    EXPECT_NE(out().find("refused: "), std::string::npos) << out();
    EXPECT_EQ(out().find("protocol modbus"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
}

// The whole of the file at `path`.
std::string tree_text(const fs::path& path) {
    const std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// `scadactl config commit` with real children (the review of slice 102d;
// D-210): the tree validated into `versions/<n>.tmp`, checked, confirmed,
// copied from `staging/` with its `config_id` checked, made the active
// version and its apply observed.
class CommitProcess : public ValidateProcess {
protected:
    // Stages `files`, then commits with `confirm` and `comment`: the exit
    // code; the output in `out()`, `err()`.
    int stage_and_commit(const conf::Files& files, bool confirm,
                         std::optional<std::string> comment,
                         bool json = false) {
        write_source(
            std::map<std::string, std::string>(files.begin(), files.end()));
        std::ostringstream staged;
        EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                           .source = source().string(),
                                           .json = false,
                                           .confirm = false,
                                           .comment = {}},
                             context(), staged, staged),
                  EXIT_OK)
            << staged.str();
        return commit(confirm, std::move(comment), json);
    }

    int commit(bool confirm, std::optional<std::string> comment,
               bool json = false) {
        commit_out_.str({});
        commit_err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::COMMIT,
                                        .source = {},
                                        .json = json,
                                        .confirm = confirm,
                                        .comment = std::move(comment)},
                          context(), commit_out_, commit_err_);
    }

    [[nodiscard]] std::string said() const {
        return commit_out_.str() + commit_err_.str();
    }

    // The names in `versions/`.
    [[nodiscard]] std::vector<std::string> versions() const {
        std::vector<std::string> names;
        if (fs::exists(store() / "versions")) {
            for (const fs::directory_entry& entry :
                 fs::directory_iterator(store() / "versions")) {
                names.push_back(entry.path().filename().string());
            }
        }
        std::ranges::sort(names);
        return names;
    }

    [[nodiscard]] confstore::Version active() const {
        const Result<confstore::Store> opened =
            confstore::Store::open(store().string());
        EXPECT_TRUE(opened.ok());
        if (!opened.ok()) {
            return {};
        }
        Result<confstore::Version> version = opened.value().open_active();
        EXPECT_TRUE(version.ok()) << version.status().message();
        return version.ok() ? std::move(version).value() : confstore::Version{};
    }

    // At the observer's first wait, `tagd` reports the active version
    // applied in a generation of its tag set.
    void report_applied_at_first_wait() { report_applied_from(0); }

    // From the first wait at or past `steady_ms` on the observer's clock,
    // `tagd` reports the active version applied.
    void report_applied_from(std::int64_t steady_ms) {
        observer_clock().on_wait([this, steady_ms] {
            if (observer_clock().steady_ms() < steady_ms) {
                return;
            }
            const confstore::Version now = active();
            reports().set_generation(now.meta.config_hash);
            const std::optional<std::uint64_t> tag =
                confcommit::config_id_tag(now.meta.config_id);
            ASSERT_TRUE(tag.has_value());
            reports().report("tagd", tag.value_or(0),
                             confcommit::STATE_APPLIED);
        });
    }

private:
    std::ostringstream commit_out_;
    std::ostringstream commit_err_;
};

// In this build no service reports a new version while it runs: the commit
// stands, active, and ends incomplete, exit 3 with the Q1 text (the lead's
// ruling of 2026-12-02). Its tree is the staged one, byte for byte.
TEST_F(CommitProcess, ACommitStandsAndEndsIncomplete) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(files, true, "ana: first tree"), EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    const confstore::Version version = active();
    EXPECT_EQ(version.number, 1U);
    EXPECT_EQ(version.meta.comment, "ana: first tree");
    EXPECT_EQ(version.meta.author.name, "root");
    EXPECT_EQ(version.meta.author.uid, 0U);
    EXPECT_EQ(version.meta.time_ms, test_support::NOW_MS);
    EXPECT_FALSE(version.meta.parent.has_value());
    EXPECT_EQ(tree_at(store() / "versions" / "1" / "tree"), tree_at(staging()));
    EXPECT_TRUE(fs::is_regular_file(store() / "versions" / "1" / "expanded" /
                                    "io.json"));
    // `checked`: each protocol's checker's build, the digest of the file
    // that ran (D-212), in byte order.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd checker(::open((context().driver_dir / "scada-io").c_str(),
                            O_RDONLY | O_CLOEXEC));
    const Result<std::string> build = conf::executable_build(checker.get());
    ASSERT_TRUE(build.ok());
    ASSERT_EQ(version.meta.checked.size(), 2U);
    EXPECT_EQ(version.meta.checked[0].protocol, "io");
    EXPECT_EQ(version.meta.checked[1].protocol, "modbus");
    EXPECT_EQ(version.meta.checked[0].build, build.value());
    EXPECT_EQ(version.meta.checked[1].build, build.value());
    EXPECT_NE(said().find("active as version 1; the running services do not "
                          "apply it now; it takes effect when scada-tagd "
                          "next starts"),
              std::string::npos)
        << said();
    EXPECT_NE(said().find("Ctrl-C is safe"), std::string::npos) << said();
    EXPECT_NE(said().find("not installed: alarm, api, audit, cmd, control, "
                          "hist"),
              std::string::npos)
        << said();
    EXPECT_TRUE(prompter().questions().empty());
}

// All reports in: applied, exit 0, with the time taken; --json gives the
// result word and the version.
TEST_F(CommitProcess, AnAppliedCommitExitsZero) {
    report_applied_at_first_wait();
    ASSERT_EQ(stage_and_commit(tree_checked_as("accept", "accept"), true, "ana",
                               /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"({"command":"commit","outcome":"applied",)"
                          R"("version":1,)"),
              std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
}

// The tree a commit refuses leaves no version and no `.tmp`.
TEST_F(CommitProcess, ARefusedTreeCommitsNothing) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("refuse", "accept"), true, "ana"),
        EXIT_FAILED)
        << said();
    EXPECT_NE(said().find("error CF-650"), std::string::npos) << said();
    EXPECT_NE(said().find("nothing was committed"), std::string::npos)
        << said();
    EXPECT_TRUE(versions().empty());
}

// The question says what the commit does, waits 5 min at most, and only
// y or yes go on; anything else is exit 2 with nothing committed.
TEST_F(CommitProcess, OnlyAYesCommits) {
    prompter().set_interactive(true);
    prompter().answer("n");
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), false, "ana"),
        EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U);
    const std::string& question = prompter().questions().front();
    EXPECT_NE(question.find("Commit version 1 (config_id "), std::string::npos)
        << question;
    EXPECT_NE(question.find("a restart"), std::string::npos) << question;
    EXPECT_NE(question.find("It removes no output."), std::string::npos)
        << question;
    EXPECT_NE(question.find("generation_change_limit (5 s)"), std::string::npos)
        << question;
    EXPECT_NE(question.find("Not installed, not waited for: alarm, api, "
                            "audit, cmd, control, hist."),
              std::string::npos)
        << question;
    EXPECT_NE(question.find("2 warnings."), std::string::npos) << question;
    EXPECT_EQ(prompter().limits().front(), PROMPT_WAIT);
    EXPECT_TRUE(versions().empty());
    // No answer at all (end of input, the time out, a signal) is a no.
    EXPECT_EQ(commit(false, "ana"), EXIT_REFUSED) << said();
    EXPECT_TRUE(versions().empty());
    prompter().answer("yes");
    EXPECT_EQ(commit(false, "ana"), EXIT_INCOMPLETE) << said();
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
}

// Without --comment the comment is asked; an empty one commits nothing.
TEST_F(CommitProcess, TheCommentIsAskedWhenNotGiven) {
    prompter().set_interactive(true);
    prompter().answer("");
    ASSERT_EQ(stage_and_commit(tree_checked_as("accept", "accept"), true,
                               std::nullopt),
              EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U);
    EXPECT_NE(prompter().questions().front().find("name yourself"),
              std::string::npos);
    EXPECT_TRUE(versions().empty());
    prompter().answer("ana: limits of pump 2");
    ASSERT_EQ(commit(true, std::nullopt), EXIT_INCOMPLETE) << said();
    EXPECT_EQ(active().meta.comment, "ana: limits of pump 2");
}

// B1: the bytes committed are the bytes validated. A staged file changed
// while the question is open is caught by the copy's config_id.
TEST_F(CommitProcess, AStagedTreeChangedAfterValidationIsNotCommitted) {
    prompter().set_interactive(true);
    prompter().answer("y");
    prompter().on_ask([this] {
        std::ofstream(staging() / "system.yaml", std::ios::app) << "# late\n";
    });
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), false, "ana"),
        EXIT_FAILED)
        << said();
    EXPECT_NE(said().find("staging/ changed after it was validated"),
              std::string::npos)
        << said();
    EXPECT_TRUE(versions().empty());
}

// What was confirmed must still hold after the answer: a generation that
// changed meanwhile changes the kind, and nothing is committed.
TEST_F(CommitProcess, AGenerationChangedDuringTheQuestionCommitsNothing) {
    prompter().set_interactive(true);
    prompter().answer("y");
    prompter().on_ask([this] {
        // The tag set of `<n>.tmp`, now running: a reload, not a restart.
        const fs::path names =
            store() / "versions" / "1.tmp" / "tag-set-names.json";
        std::string detail;
        const Result<conf::TagSetNames> parsed =
            conf::parse_tag_set_names(tree_text(names), detail);
        ASSERT_TRUE(parsed.ok()) << detail;
        reports().set_generation(parsed.value().config_hash);
    });
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), false, "ana"),
        EXIT_FAILED)
        << said();
    EXPECT_NE(said().find("the running generation changed"), std::string::npos)
        << said();
    EXPECT_TRUE(versions().empty());
}

// A manual commit of the active tree is refused before anything moves
// (D-210), and the version after it gets the next number and its parent.
TEST_F(CommitProcess, TheActiveTreeIsNotCommittedAgain) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(files, true, "ana"), EXIT_INCOMPLETE) << said();
    ASSERT_EQ(commit(true, "ana: again"), EXIT_FAILED) << said();
    EXPECT_NE(said().find("nothing to commit: the staged tree is the active "
                          "one"),
              std::string::npos)
        << said();
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    conf::Files changed = files;
    changed.at("system.yaml") += "# second\n";
    ASSERT_EQ(stage_and_commit(changed, true, "ana: second"), EXIT_INCOMPLETE)
        << said();
    // The number the refused commit had is free again: it never became a
    // version, and the history names it nowhere.
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().number, 2U);
    EXPECT_EQ(active().meta.parent, 1U);
}

// A Ctrl-C during the observation ends it at once: the commit stands,
// recorded incomplete (Q1).
TEST_F(CommitProcess, AnInterruptDuringTheObservationLeavesTheCommit) {
    observer_clock().on_wait([] { ASSERT_EQ(::raise(SIGINT), 0); });
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(active().number, 1U);
    EXPECT_LT(observer_clock().steady_ms(), confcommit::OBSERVE_WINDOW.count());
}

// The apply cannot be observed after `active` moved: the commit stands,
// so exit 3 as for incomplete, never 1, which a script reads as nothing
// committed; --json gives the version and the reason (the review of PR
// 262).
TEST_F(CommitProcess, AnApplyThatCannotBeObservedStillCommits) {
    reports().fail_processes(
        Status(StatusCode::IO_ERROR, "the tag database cannot be read"));
    ASSERT_EQ(stage_and_commit(tree_checked_as("accept", "accept"), true, "ana",
                               /*json=*/true),
              EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(active().number, 1U);
    EXPECT_NE(said().find(R"({"command":"commit","outcome":"unobserved",)"
                          R"("version":1,"config_id":")"),
              std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("error":"the tag database cannot be read"})"),
              std::string::npos)
        << said();
    EXPECT_NE(said().find("is committed and active, but its apply could not "
                          "be observed"),
              std::string::npos)
        << said();
}

// A Ctrl-C after the answer and before the commit: nothing is committed,
// and the `<n>.tmp` goes (Q1; the review of PR 262).
TEST_F(CommitProcess, AStopAfterTheAnswerCommitsNothing) {
    prompter().set_interactive(true);
    prompter().answer("y");
    prompter().on_ask([] { ASSERT_EQ(::raise(SIGINT), 0); });
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), false, "ana"),
        EXIT_FAILED)
        << said();
    EXPECT_NE(said().find("interrupted: nothing was committed"),
              std::string::npos)
        << said();
    EXPECT_TRUE(versions().empty());
}

// The tree's generation_change_limit is the observer's limit for a
// restart: tagd applied after 3 s is late under a limit of 2 s, and
// applied under the default 5 s (the review of PR 262).
TEST_F(CommitProcess, TheRestartLimitIsTheTrees) {
    constexpr std::int64_t APPLIED_AT_MS = 3000;
    report_applied_from(APPLIED_AT_MS);
    ASSERT_EQ(stage_and_commit(tree_checked_as("accept", "accept"), true, "ana",
                               /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
    conf::Files tight = tree_checked_as("accept", "accept");
    tight.at("system.yaml") += "data_plane: { generation_change_limit: 2s }\n";
    // No generation runs: a restart again, not a reload (whose limit is
    // 2 s whatever the tree says).
    reports().set_generation(std::nullopt);
    report_applied_from(observer_clock().steady_ms() + APPLIED_AT_MS);
    ASSERT_EQ(stage_and_commit(tight, true, "ana: tighter", /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"("outcome":"late")"), std::string::npos) << said();
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
}

// A restart's question names each output it removes with its on_shutdown
// action in the active version's fail-safe table (Q3; the review of PR
// 262); an output kept is not named.
TEST_F(CommitProcess, TheQuestionNamesTheRemovedOutputs) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(files, true, "ana"), EXIT_INCOMPLETE) << said();
    conf::Files fewer = files;
    fewer.at("outputs/ps1.yaml") =
        "outputs:\n"
        "  - { name: ps1.e, area: ps1, kind: single, target: ps1.io.lamp, "
        "no_feedback: true, interlocks: [], safe_state: off }\n";
    prompter().set_interactive(true);
    prompter().answer("n");
    ASSERT_EQ(stage_and_commit(fewer, false, "ana: no a"), EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U);
    const std::string& question = prompter().questions().front();
    EXPECT_NE(question.find("The outputs it removes, each to its on_shutdown "
                            "action of the active version:\n    ps1.a: hold\n"),
              std::string::npos)
        << question;
    EXPECT_EQ(question.find("ps1.e"), std::string::npos) << question;
}

// Without --json the same: exit 3 and the plain text (the review of PR
// 262).
TEST_F(CommitProcess, AnUnobservedApplyIsExitThreeInText) {
    reports().fail_processes(
        Status(StatusCode::IO_ERROR, "the tag database cannot be read"));
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(active().number, 1U);
    EXPECT_NE(said().find("version 1 is committed and active, but its apply "
                          "could not be observed: the tag database cannot be "
                          "read; the next config command observes it"),
              std::string::npos)
        << said();
}

// S1 of the review of PR 262: an active expanded file that cannot be read
// refuses the commit before the question, so that a read error can never
// read as "It removes no output".
TEST_F(CommitProcess, AnUnreadableActiveExpandedFileAsksNothing) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(files, true, "ana"), EXIT_INCOMPLETE) << said();
    const fs::path expanded =
        store() / "versions" / "1" / "expanded" / "io.json";
    fs::permissions(expanded, fs::perms::owner_write, fs::perm_options::add);
    std::ofstream(expanded, std::ios::binary | std::ios::trunc)
        << R"({"format":"scada-expanded","format_version":"1")";
    conf::Files changed = files;
    changed.at("system.yaml") += "# second\n";
    prompter().set_interactive(true);
    prompter().answer("y");
    ASSERT_EQ(stage_and_commit(changed, false, "ana: second"), EXIT_FAILED)
        << said();
    EXPECT_TRUE(prompter().questions().empty());
    EXPECT_NE(said().find("an expanded file of a version cannot be read back"),
              std::string::npos)
        << said();
    EXPECT_EQ(said().find("It removes no output"), std::string::npos) << said();
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
}

// A tree with no expanded file has no output and no writer: the question
// does not print a generation_change_limit of 0 s (the review of PR 262).
TEST_F(CommitProcess, NoExpandedFileMeansNoLimitLine) {
    prompter().set_interactive(true);
    prompter().answer("n");
    ASSERT_EQ(stage_and_commit(
                  conf::Files{{"system.yaml", std::string(conf::SYSTEM)}},
                  false, "ana"),
              EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U) << said();
    const std::string& question = prompter().questions().front();
    EXPECT_NE(question.find("a restart"), std::string::npos) << question;
    EXPECT_EQ(question.find("generation_change_limit"), std::string::npos)
        << question;
}

// How long a test waits for the log to reach its sink.
constexpr std::chrono::seconds FLUSH_WAIT{5};

// Keeps each record's message and `MESSAGE_ID`, for the few boot tests that
// read the log (boot_test.cpp reads it in full).
class MessageSink final : public LogSink {
public:
    using Kept = std::vector<std::pair<std::string, std::string>>;

    explicit MessageSink(std::shared_ptr<Kept> kept) : kept_(std::move(kept)) {}

    Status write(const LogRecord& record) noexcept override {
        try {
            std::string message_id;
            for (const LogField& field : record.fields) {
                if (field.key == "MESSAGE_ID") {
                    message_id = std::string(field.value);
                }
            }
            const std::lock_guard guard(mutex_);
            kept_->emplace_back(std::string(record.message),
                                std::move(message_id));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    std::mutex mutex_;
    std::shared_ptr<Kept> kept_;
};

// `scada-conf --recover` at a unit's first start (13.5, 0.16): the
// installed tree, validated through stage 7, is committed as version 1,
// origin `initial`, and its apply left `started` for `--observe`.
class BootProcess : public CommitProcess {
protected:
    void SetUp() override {
        CommitProcess::SetUp();
        Result<Logger> made = Logger::create(
            std::make_unique<MessageSink>(kept_),
            LoggerOptions{.component = "scada-conf-test",
                          .min_level = LogLevel::DEBUG,
                          .queue_capacity = LOG_DEFAULT_QUEUE_CAPACITY});
        ASSERT_TRUE(made.ok());
        log_.emplace(std::move(made).value());
        context().initial_tree = store().parent_path() / "initial-tree";
    }

    // Installs `files` as the first-start tree, readable by the check user.
    void install_tree(const conf::Files& files) {
        const fs::path tree = context().initial_tree;
        fs::remove_all(tree);
        for (const auto& [path, text] : files) {
            const fs::path full = tree / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << text;
        }
        for (const fs::directory_entry& entry :
             fs::recursive_directory_iterator(tree)) {
            fs::permissions(
                entry.path(),
                fs::perms::others_read | fs::perms::group_read |
                    (entry.is_directory()
                         ? fs::perms::others_exec | fs::perms::group_exec
                         : fs::perms::none),
                fs::perm_options::add);
        }
        fs::permissions(tree,
                        fs::perms::others_read | fs::perms::others_exec |
                            fs::perms::group_read | fs::perms::group_exec,
                        fs::perm_options::add);
    }

    int recover() {
        if (!log_.has_value()) {
            return -1;
        }
        return run_recover(context(), log_.value());
    }

    int observe() {
        if (!log_.has_value()) {
            return -1;
        }
        return run_observe(context(), log_.value());
    }

    // The messages logged with `message_id`, after a flush.
    [[nodiscard]] std::vector<std::string> logged_with(
        std::string_view message_id) {
        std::vector<std::string> found;
        if (!log_.has_value() || !log_->flush(FLUSH_WAIT).ok()) {
            ADD_FAILURE() << "the log did not flush";
            return found;
        }
        for (const auto& [message, id] : *kept_) {
            if (id == message_id) {
                found.push_back(message);
            }
        }
        return found;
    }

    // The test checker as `scada-drv-modbus`, with `more` appended: another
    // build of a driver that still runs.
    void update_driver(std::string_view more) {
        std::ofstream(context().driver_dir / "scada-drv-modbus",
                      std::ios::binary | std::ios::app)
            << more;
    }

    // The `started` entry of `version` in the history.
    [[nodiscard]] std::optional<confstore::StartedEntry> started(
        confstore::VersionNumber version) const {
        const Result<confstore::Store> opened =
            confstore::Store::open(store().string());
        if (!opened.ok()) {
            return std::nullopt;
        }
        const Result<std::string> text =
            confstore::read_file_at(opened.value().descriptor(), "history",
                                    confstore::MAX_HISTORY_BYTES);
        if (!text.ok()) {
            return std::nullopt;
        }
        const Result<confstore::History> history =
            confstore::read_history(text.value());
        if (!history.ok()) {
            return std::nullopt;
        }
        for (const confstore::HistoryEntry& entry : history.value().entries) {
            const auto* found = std::get_if<confstore::StartedEntry>(&entry);
            if (found != nullptr && found->version == version) {
                return *found;
            }
        }
        return std::nullopt;
    }

private:
    std::shared_ptr<MessageSink::Kept> kept_ =
        std::make_shared<MessageSink::Kept>();
    std::optional<Logger> log_;
};

// The users `deploy/sysusers.d/scada-processes.conf` defines, each with its
// own uid from 20000 up.
std::map<std::string, std::uint32_t, std::less<>> installed_users() {
    constexpr std::uint32_t FIRST_UID = 20'000;
    std::map<std::string, std::uint32_t, std::less<>> users;
    std::ifstream file(SCADA_CONFCTL_SYSUSERS_FILE);
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("u ")) {
            const auto uid =
                static_cast<std::uint32_t>(FIRST_UID + users.size());
            users.emplace(line.substr(2, line.find(' ', 2) - 2), uid);
        }
    }
    return users;
}

TEST_F(BootProcess, TheTreeThePackageInstallsIsCommittedAtTheFirstStart) {
    conf::Files files;
    const fs::path source(SCADA_CONFCTL_INITIAL_TREE_SOURCE);
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(source)) {
        if (entry.is_regular_file()) {
            const std::ifstream file(entry.path(), std::ios::binary);
            std::ostringstream text;
            text << file.rdbuf();
            files.emplace(fs::relative(entry.path(), source).string(),
                          text.str());
        }
    }
    ASSERT_EQ(files.size(), 1U);
    install_tree(files);
    // The users the install tree creates, not the fixture's table (the
    // review of PR 272): each with a uid of its own, as systemd-sysusers
    // gives them.
    const conf::FixedUidLookup installed(installed_users());
    context().users = &installed;
    ASSERT_EQ(recover(), BOOT_OK);
    EXPECT_EQ(active().number, 1U);
    EXPECT_EQ(tree_at(store() / "versions" / "1" / "tree"),
              tree_at(context().initial_tree));
}

TEST_F(BootProcess, TheFirstStartCommitsTheInstalledTree) {
    install_tree({{"system.yaml", std::string(conf::SYSTEM)}});
    ASSERT_EQ(recover(), BOOT_OK);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    const confstore::Version version = active();
    EXPECT_EQ(version.number, 1U);
    EXPECT_EQ(version.meta.comment, "first start");
    EXPECT_EQ(version.meta.author.uid, 0U);
    EXPECT_EQ(tree_at(store() / "versions" / "1" / "tree"),
              tree_at(context().initial_tree));
    const std::optional<confstore::StartedEntry> entry = started(1);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::INITIAL);
    // Not observed: `--observe` records the result.
    const Result<confstore::Store> opened =
        confstore::Store::open(store().string());
    ASSERT_TRUE(opened.ok());
    const Result<std::string> apply = confstore::read_file_at(
        opened.value().descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    ASSERT_TRUE(apply.ok());
    const Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(apply.value());
    ASSERT_TRUE(record.ok());
    EXPECT_EQ(record.value().state, confstore::ApplyState::STARTED);
    // A second start commits nothing more.
    ASSERT_EQ(recover(), BOOT_OK);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
}

// The check after a driver update (13.1): an unchanged build runs no
// check; a changed one that still accepts the active version passes; one
// that cannot run refuses it, exit 2 (13), and the store is not changed.
TEST_F(BootProcess, ADriverUpdateIsCheckedAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(observe(), BOOT_OK);
    update_driver("another build");
    EXPECT_EQ(observe(), BOOT_OK);
    const fs::path driver = context().driver_dir / "scada-drv-modbus";
    fs::remove(driver);
    std::ofstream(driver, std::ios::binary) << "not a program\n";
    fs::permissions(driver, fs::perms::owner_all | fs::perms::group_read |
                                fs::perms::group_exec | fs::perms::others_read |
                                fs::perms::others_exec);
    EXPECT_EQ(observe(), BOOT_CHECK_REFUSED);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_EQ(active().number, 1U);
}

// The users of the unit with `process`'s user given `uid`.
std::map<std::string, std::uint32_t, std::less<>> users_with(
    const std::string& process, std::uint32_t uid) {
    std::map<std::string, std::uint32_t, std::less<>> users =
        conf::unit_users();
    users["scada-" + process] = uid;
    return users;
}

// The automatic commit of a changed uid (13.2, 0.16): the active tree,
// copied into rechecked.tmp/, validated again and committed with origin
// `uid`; the full rebuild agrees (another `config_hash`), staging/ is not
// touched, and rechecked.tmp/ is gone after.
TEST_F(BootProcess, AChangedUidCommitsTheActiveTreeAgain) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(files, true, "ana"), EXIT_INCOMPLETE) << said();
    // The same users: nothing changed, nothing committed.
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    // An operator's staged edit, which must survive.
    std::ofstream(staging() / "system.yaml", std::ios::app) << "# staged\n";
    const auto staged = tree_at(staging());
    const conf::FixedUidLookup changed(users_with("io", 4321));
    context().users = &changed;
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    const confstore::Version two = active();
    EXPECT_EQ(two.number, 2U);
    EXPECT_EQ(two.meta.comment, "service uid changed");
    EXPECT_EQ(tree_at(store() / "versions" / "2" / "tree"),
              tree_at(store() / "versions" / "1" / "tree"));
    const std::optional<confstore::StartedEntry> entry = started(2);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::UID);
    // The rebuild of the tag set gives another hash: the lookup found
    // exactly that change.
    const Result<confstore::Store> opened =
        confstore::Store::open(store().string());
    ASSERT_TRUE(opened.ok());
    const Result<confstore::Version> one = opened.value().open_version(1);
    ASSERT_TRUE(one.ok());
    EXPECT_NE(one.value().meta.config_hash, two.meta.config_hash);
    EXPECT_EQ(tree_at(staging()), staged);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    // Once committed, the uids agree again: nothing more.
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
}

// A changed expanded format commits the active tree again with origin
// `format` (13.3, 0.16).
TEST_F(BootProcess, AChangedFormatCommitsTheActiveTreeAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    const fs::path meta_path = store() / "versions" / "1" / "meta.json";
    fs::permissions(meta_path, fs::perms::owner_write, fs::perm_options::add);
    std::string text = tree_text(meta_path);
    const std::string from = R"("expanded_format":"1")";
    ASSERT_NE(text.find(from), std::string::npos) << text;
    text.replace(text.find(from), from.size(), R"("expanded_format":"2")");
    std::ofstream(meta_path, std::ios::trunc | std::ios::binary) << text;
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "expanded format changed");
    EXPECT_EQ(active().meta.expanded_format, "1");
    const std::optional<confstore::StartedEntry> entry = started(2);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::FORMAT);
}

// A refused automatic commit leaves active as it is: exit 4 (13.2), and
// rechecked.tmp/ is removed.
TEST_F(BootProcess, ARefusedAutomaticCommitLeavesActive) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    const fs::path driver = context().driver_dir / "scada-drv-modbus";
    fs::remove(driver);
    const conf::FixedUidLookup changed(users_with("io", 4321));
    context().users = &changed;
    EXPECT_EQ(observe(), BOOT_AUTOMATIC_REFUSED);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_EQ(active().number, 1U);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The C++ review of PR 270: an automatic commit whose apply scada-tagd
// refuses is switched back by the observer (13.5) and logged as the failed
// apply it is, not as a refused commit; `active` stays as it was, so the
// exit is 4 (13: "active stays as it is").
TEST_F(BootProcess, AnAutomaticCommitWhoseApplyFailsIsSwitchedBack) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    const conf::FixedUidLookup changed(users_with("io", 4321));
    context().users = &changed;
    reports().refuse_next_apply();
    EXPECT_EQ(observe(), BOOT_AUTOMATIC_REFUSED);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().number, 1U);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    const std::vector<std::string> lines =
        logged_with(MESSAGE_AUTOMATIC_REFUSED);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("failed to apply"), std::string::npos) << lines[0];
}

// A first-start tree that does not validate is not committed: exit 1, and
// the services go on waiting for `active`.
TEST_F(BootProcess, ARefusedFirstTreeCommitsNothing) {
    install_tree({{"system.yaml", "unit: [\n"}});
    EXPECT_EQ(recover(), BOOT_FAILED);
    EXPECT_TRUE(versions().empty());
    // No installed tree at all.
    fs::remove_all(context().initial_tree);
    EXPECT_EQ(recover(), BOOT_FAILED);
    EXPECT_TRUE(versions().empty());
}

}  // namespace
}  // namespace scada::confctl
