// `scadactl config validate` with real children (configuration schemas 13.1;
// decision D-208): the staged tree validated by `scada-conf
// --validate-child` and checked by the test checker as each protocol's
// driver, nothing written in the store. As root the children run as nobody;
// otherwise as the caller (13.1, "A test build"). Not in a sanitizer build.
// Invented names only.

#include "commit_fixture.h"
#include "confctl_fixture.h"
#include "expand_cases.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include "tagd_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/tag_reports.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/boot.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/test/child_process.h"
#include "scada/test/net_namespace.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iostream>
#include <iterator>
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
                                           .comment = {},
                                           .version = {},
                                           .limit = {},
                                           .old_version = {},
                                           .new_version = {},
                                           .files_only = false},
                             context(), staged, staged_err),
                  EXIT_OK)
            << staged.str() << staged_err.str();
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                        .source = {},
                                        .json = false,
                                        .confirm = false,
                                        .comment = {},
                                        .version = {},
                                        .limit = {},
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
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
    EXPECT_NE(out().find("warning CW-701"), std::string::npos) << out();
    EXPECT_NE(out().find("\naccepted: config_id "), std::string::npos) << out();
    EXPECT_NE(out().find(", 2 warnings\n"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
    EXPECT_EQ(tree_at(staging()).size(), files.size());
}

// #521 (CS 0.29, D-341): at 100 ms a unit, 10 units fill the 1 s period
// exactly and 20 need 2 s.
constexpr int UNITS_AT_THE_PERIOD = 10;
constexpr int UNITS_OVER_THE_PERIOD = 20;
constexpr int UNPACED_UNITS = 5;

// A Modbus TCP gateway `name` at `host` with `units` meters of one point in
// group `fast` (1 s), paced at `pacing`. The hosts are documentation
// addresses; a check connects to nothing.
std::string paced_gateway(std::string_view name, std::string_view host,
                          int units, std::string_view pacing) {
    std::string text = "channel:\n  name: " + std::string(name) +
                       "\n  type: tcp\n  host: " + std::string(host) +
                       "\n  min_request_interval: " + std::string(pacing) +
                       "\n  poll_groups:\n    fast: { period: 1s, "
                       "priority: 1 }\ndevices:\n";
    for (int unit = 1; unit <= units; ++unit) {
        text += "  - { name: ps1." + std::string(name) + "_" +
                std::to_string(unit) +
                ", template: meter_t, unit_id: " + std::to_string(unit) +
                " }\n";
    }
    return text;
}

// gw10 at `units` units paced at 100 ms, gw01 at 5 units unpaced.
conf::Files paced_tree(int units) {
    return {
        {"system.yaml",
         "unit: { id: site-0042, name: Test unit }\n"
         "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_t.yaml",
         "template: meter_t\nprotocol: modbus\npoints:\n"
         "  - { name: flow, address: { table: holding, register: 1, type: "
         "uint16 }, poll_group: fast }\n"},
        {"drivers/modbus/gw10.yaml",
         paced_gateway("gw10", "192.0.2.10", units, "100ms")},
        {"drivers/modbus/gw01.yaml",
         paced_gateway("gw01", "192.0.2.11", UNPACED_UNITS, "0s")},
    };
}

// Stage 7 runs the real scada-drv-modbus check, which gives CW-606 for a
// gateway its pacing cannot serve, and nothing for one it can.
class PacedGateway : public ValidateProcess {
protected:
    void SetUp() override {
        ValidateProcess::SetUp();
        fs::copy_file(from_environment("SCADA_DRV_MODBUS_EXECUTABLE"),
                      context().driver_dir / "scada-drv-modbus",
                      fs::copy_options::overwrite_existing);
    }
};

TEST_F(PacedGateway, TheRealCheckWarnsCw606ForThePacedGatewayOnly) {
    ASSERT_EQ(stage_and_validate(paced_tree(UNITS_OVER_THE_PERIOD)), EXIT_OK)
        << out() << err();
    const std::string text = out();
    const std::size_t first = text.find("warning CW-606");
    ASSERT_NE(first, std::string::npos) << text;
    EXPECT_EQ(text.find("warning CW-606", first + 1), std::string::npos)
        << text;
    // At the entry `fast:` of the channel's `poll_groups`, line 7 column 5
    // of paced_gateway's text (D-341, #546), not the channel at 1:1.
    EXPECT_NE(text.find("drivers/modbus/gw10.yaml:7:5: warning CW-606"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("channel gw10: poll group fast needs about 2s per "
                        "cycle at the configured pacing, its period is 1s"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("channel gw01"), std::string::npos) << text;
    EXPECT_NE(text.find("\naccepted: config_id "), std::string::npos) << text;
    EXPECT_TRUE(written().empty());
}

// A serial line at 1200 bit/s whose group `fast` has 100 ms: one request
// and its answer of each meter take longer on the line alone. The device
// path is a placeholder; a check opens nothing.
conf::Files slow_line_tree() {
    std::string line =
        "channel:\n  name: line1\n  type: rtu\n"
        "  device: /dev/serial/by-path/platform-serial1\n  baud: 1200\n"
        "  poll_groups:\n    fast: { period: 100ms, priority: 1 }\n"
        "devices:\n";
    for (int unit = 1; unit <= UNPACED_UNITS; ++unit) {
        line += "  - { name: ps1.line1_" + std::to_string(unit) +
                ", template: meter_t, unit_id: " + std::to_string(unit) +
                " }\n";
    }
    conf::Files files = paced_tree(UNITS_AT_THE_PERIOD);
    files.erase("drivers/modbus/gw10.yaml");
    files.erase("drivers/modbus/gw01.yaml");
    files.emplace("drivers/modbus/line1.yaml", std::move(line));
    return files;
}

// CW-608 shares CW-606's place (D-341, #546): at the group's entry, line 7
// column 5 of the channel's file.
TEST_F(PacedGateway, ALineTooSlowForItsGroupIsCw608AtTheGroup) {
    ASSERT_EQ(stage_and_validate(slow_line_tree()), EXIT_OK) << out() << err();
    const std::string text = out();
    EXPECT_NE(text.find("drivers/modbus/line1.yaml:7:5: warning CW-608: "
                        "channel line1: poll group fast needs "),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("\naccepted: config_id "), std::string::npos) << text;
}

TEST_F(PacedGateway, AGatewayThatFillsItsPeriodExactlyIsNotWarned) {
    // 10 units x 100 ms is the 1 s period itself (D-341).
    ASSERT_EQ(stage_and_validate(paced_tree(UNITS_AT_THE_PERIOD)), EXIT_OK)
        << out() << err();
    EXPECT_EQ(out().find("CW-606"), std::string::npos) << out();
    EXPECT_NE(out().find("\naccepted: config_id "), std::string::npos) << out();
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
                                           .comment = {},
                                           .version = {},
                                           .limit = {},
                                           .old_version = {},
                                           .new_version = {},
                                           .files_only = false},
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
                                        .comment = std::move(comment),
                                        .version = {},
                                        .limit = {},
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
                          context(), commit_out_, commit_err_);
    }

    // `config rollback`, confirmed, to `version` or to the one active
    // before (D-225): the exit code; the output in `said()`.
    int rollback(std::optional<std::uint64_t> version,
                 std::optional<std::string> comment = "ana: roll back",
                 bool json = false, bool confirm = true) {
        commit_out_.str({});
        commit_err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::ROLLBACK,
                                        .source = {},
                                        .json = json,
                                        .confirm = confirm,
                                        .comment = std::move(comment),
                                        .version = version,
                                        .limit = {},
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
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

// A tree with CW-606 commits and is applied: the warning never blocks
// (X-13; CS 0.29, D-341).
class PacedGatewayCommit : public CommitProcess {
protected:
    void SetUp() override {
        CommitProcess::SetUp();
        fs::copy_file(from_environment("SCADA_DRV_MODBUS_EXECUTABLE"),
                      context().driver_dir / "scada-drv-modbus",
                      fs::copy_options::overwrite_existing);
    }
};

TEST_F(PacedGatewayCommit, ATreeWithCw606CommitsAndIsApplied) {
    report_applied_at_first_wait();
    ASSERT_EQ(stage_and_commit(paced_tree(UNITS_OVER_THE_PERIOD), true,
                               "ana: paced gateway", /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"({"command":"commit","outcome":"applied",)"
                          R"("version":1,)"),
              std::string::npos)
        << said();
}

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
    EXPECT_NE(said().find("active as version 1; not every running service "
                          "reported it applied within 30 s"),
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

    // Version 1 as a build before 0.21 made it: no `validator` (D-271).
    void forget_validator() {
        const fs::path path = store() / "versions" / "1" / "validator";
        ASSERT_TRUE(fs::is_regular_file(path));
        fs::remove(path);
    }

    // Whether version `version` records its validator (D-271).
    [[nodiscard]] bool records_validator(int version) const {
        return fs::is_regular_file(store() / "versions" /
                                   std::to_string(version) / "validator");
    }

    // Removes from version 1's stored tag set every tag whose name ends
    // with `suffix`, as a build that did not generate them wrote it;
    // returns how many.
    std::size_t drop_stored_tags(std::string_view suffix) {
        const fs::path path = store() / "versions" / "1" / "tag-set.json";
        std::string detail;
        Result<tag::TagSet> set =
            tag::parse_tag_set_json(tree_text(path), detail);
        if (!set.ok()) {
            ADD_FAILURE() << detail;
            return 0;
        }
        const std::size_t before = set.value().tags.size();
        std::erase_if(set.value().tags,
                      [suffix](const tag::TagDefinition& tag) {
                          return tag.name.ends_with(suffix);
                      });
        const Result<std::string> text =
            tag::write_tag_set_json(set.value(), detail);
        if (!text.ok()) {
            ADD_FAILURE() << detail;
            return 0;
        }
        fs::permissions(path, fs::perms::owner_write, fs::perm_options::add);
        std::ofstream(path, std::ios::trunc | std::ios::binary) << text.value();
        return before - set.value().tags.size();
    }

    // How many tags of version `version`'s stored tag set end with
    // `suffix`.
    std::size_t stored_tags_ending(int version, std::string_view suffix) {
        const fs::path path =
            store() / "versions" / std::to_string(version) / "tag-set.json";
        std::string detail;
        const Result<tag::TagSet> set =
            tag::parse_tag_set_json(tree_text(path), detail);
        if (!set.ok()) {
            ADD_FAILURE() << detail;
            return 0;
        }
        return static_cast<std::size_t>(std::ranges::count_if(
            set.value().tags, [suffix](const tag::TagDefinition& tag) {
                return tag.name.ends_with(suffix);
            }));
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

    // `tree_checked_as(modbus_mode, io_mode)` staged and committed,
    // confirmed, with `exit` as its exit code.
    void commit_tree(const std::string& modbus_mode, const std::string& io_mode,
                     int exit = EXIT_OK) {
        ASSERT_EQ(stage_and_commit(tree_checked_as(modbus_mode, io_mode), true,
                                   "ana"),
                  exit)
            << said();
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

// An upgrade whose build generates tags the stored tag set lacks (#308,
// D-271: `regions_refused`) commits the active tree again at the first
// start, with origin `generated`: no manual edit, which a manual commit
// could not make (`config_id` covers the tree's bytes alone). Version 1's
// stored tag set is made as an older build left it.
TEST_F(BootProcess, AnUpgradeThatAddsGeneratedTagsCommitsTheActiveTreeAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    forget_validator();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "generated tags changed");
    EXPECT_TRUE(records_validator(2));
    const std::optional<confstore::StartedEntry> entry = started(2);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::GENERATED);
    EXPECT_GT(stored_tags_ending(2, ".regions_refused"), 0U);
    EXPECT_EQ(logged_with(MESSAGE_AUTOMATIC_COMMIT).size(), 1U);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The same for configuration schemas 0.25 (#234, D-304): a store from
// before it lacks `sys.proc.tagd.foreign_layout_processes`, and the first
// start commits the active tree again with it.
TEST_F(BootProcess, AnUpgradeThatAddsTheForeignLayoutTagCommitsAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_EQ(drop_stored_tags(".foreign_layout_processes"), 1U);
    forget_validator();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "generated tags changed");
    const std::optional<confstore::StartedEntry> entry = started(2);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::GENERATED);
    EXPECT_EQ(stored_tags_ending(2, ".foreign_layout_processes"), 1U);
}

// The validator's record is a file of its own (D-271): `meta.json` of a
// version made with it is format 1, which the meta reader of a build from
// before 0.21 reads, and the file is the record its reader takes. A build
// before 0.21 opens a version's files by name and checks exact names only
// on the `<n>.tmp` it writes itself, so it is never locked out (13.2).
TEST_F(BootProcess, AVersionWithItsValidatorKeepsMetaFormatOne) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    const fs::path version = store() / "versions" / "1";
    const std::string meta = tree_text(version / "meta.json");
    EXPECT_NE(meta.find(R"("format_version":"1")"), std::string::npos) << meta;
    EXPECT_EQ(meta.find("validator"), std::string::npos) << meta;
    EXPECT_TRUE(confstore::read_meta(meta).ok());
    const Result<confstore::ValidatorIdentity> identity =
        confstore::read_validator(tree_text(version / "validator"));
    ASSERT_TRUE(identity.ok());
    EXPECT_GT(identity.value().size, 0U);
}

// An ordinary start, whose validator is the one that validated the active
// version, does not validate it again (D-271): the validator is made not
// executable, so a launch would fail the step, and the stored tag set lacks
// tags, so a validation would commit. Nothing is committed, and the status
// is 0.
TEST_F(BootProcess, AnUnchangedValidatorDoesNoValidation) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_TRUE(records_validator(1));
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    fs::permissions(
        context().validation_executable,
        fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The validator's identity changed, as an update replaces it: by its
// modification time, then by its size. Each start after such a change
// validates again, which commits for the tags the stored tag set lacks; a
// start with the same identity after that does not (D-271).
TEST_F(BootProcess, AChangedValidatorIdentityValidatesAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    const fs::path validator = context().validation_executable;
    fs::last_write_time(
        validator, fs::last_write_time(validator) + std::chrono::seconds(1));
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "generated tags changed");
    EXPECT_TRUE(records_validator(2));

    // The same identity as version 2's: nothing again.
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));

    // A byte more: another size, so a validation, which finds the tags
    // version 2 holds and commits nothing.
    std::ofstream(validator, std::ios::app | std::ios::binary) << '\n';
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_TRUE(logged_with(MESSAGE_GENERATED_REFUSED).empty());
}

// The record names the validator as it was before the commit validated
// (D-271): one replaced after that, here during the question, differs from
// the record, so the next start validates again and commits for the tags
// the stored tag set lacks. Read when the record is written, it would name
// the new file, and the start would trust tags the old one made.
TEST_F(BootProcess, AValidatorReplacedDuringTheCommitValidatesAgain) {
    const fs::path validator = context().validation_executable;
    prompter().set_interactive(true);
    prompter().answer("y");
    prompter().on_ask([&validator] {
        fs::last_write_time(validator, fs::last_write_time(validator) +
                                           std::chrono::seconds(1));
    });
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), false, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_TRUE(records_validator(1));
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "generated tags changed");
}

// A `validator` record that cannot be read counts as another validator
// (D-271): the start validates and commits for the missing tags.
TEST_F(BootProcess, AnUnreadableValidatorRecordValidatesAgain) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    const fs::path record = store() / "versions" / "1" / "validator";
    fs::permissions(record, fs::perms::owner_write, fs::perm_options::add);
    std::ofstream(record, std::ios::trunc | std::ios::binary) << "{}\n";
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().meta.comment, "generated tags changed");
}

// A start whose build makes the stored tag set again commits nothing, and
// leaves no `rechecked.tmp/` (D-271).
TEST_F(BootProcess, AnUnchangedStartCommitsNothing) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    EXPECT_TRUE(logged_with(MESSAGE_AUTOMATIC_COMMIT).empty());
}

// An active tree this build refuses, with nothing to commit for, is
// status 4 with the record of D-271, and nothing moves: the update's fault,
// which a person must look at. Version 1's stored tree is given a key no
// schema has, as a build with another schema would see it.
TEST_F(BootProcess, AnActiveTreeThisBuildRefusesIsStatusFour) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    const fs::path system = store() / "versions" / "1" / "tree" / "system.yaml";
    ASSERT_TRUE(fs::is_regular_file(system));
    fs::permissions(system, fs::perms::owner_write, fs::perm_options::add);
    std::ofstream(system, std::ios::app) << "no_such_key: 1\n";
    forget_validator();
    EXPECT_EQ(observe(), BOOT_AUTOMATIC_REFUSED);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    EXPECT_EQ(logged_with(MESSAGE_GENERATED_REFUSED).size(), 1U);
}

// The automatic commit for changed generated tags refused (here stage 7:
// the driver's checker is gone) is status 4, as the other automatic
// commits, with a record of its own (D-271).
TEST_F(BootProcess, ARefusedCommitForGeneratedTagsHasItsOwnRecord) {
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana"),
        EXIT_INCOMPLETE)
        << said();
    ASSERT_GT(drop_stored_tags(".regions_refused"), 0U);
    forget_validator();
    fs::remove(context().driver_dir / "scada-drv-modbus");
    EXPECT_EQ(observe(), BOOT_AUTOMATIC_REFUSED);
    EXPECT_EQ(versions(), std::vector<std::string>{"1"});
    EXPECT_EQ(active().number, 1U);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    EXPECT_EQ(logged_with(MESSAGE_GENERATED_REFUSED).size(), 1U);
    EXPECT_TRUE(logged_with(MESSAGE_AUTOMATIC_REFUSED).empty());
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

// `scadactl config rollback` (13.2, 0.18; D-225): a new version whose
// tree is the restored one's, byte for byte, committed as a commit is from
// a copy in `rechecked.tmp/`, its origin and the version it restores in
// the history, its apply observed; `staging/` is not touched and
// `rechecked.tmp/` is gone after.
TEST_F(BootProcess, ARollbackRestoresTheVersionActiveBefore) {
    report_applied_at_first_wait();
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana: one"),
        EXIT_OK)
        << said();
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("warn", "accept"), true, "ana: two"),
        EXIT_OK)
        << said();
    const auto staged = tree_at(staging());
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2", "3"}));
    const confstore::Version three = active();
    EXPECT_EQ(three.number, 3U);
    EXPECT_EQ(three.meta.parent, 2U);
    EXPECT_EQ(three.meta.comment, "ana: roll back");
    EXPECT_EQ(tree_at(store() / "versions" / "3" / "tree"),
              tree_at(store() / "versions" / "1" / "tree"));
    const Result<confstore::Store> opened =
        confstore::Store::open(store().string());
    ASSERT_TRUE(opened.ok());
    const Result<confstore::Version> one = opened.value().open_version(1);
    ASSERT_TRUE(one.ok());
    EXPECT_EQ(three.meta.config_id, one.value().meta.config_id);
    EXPECT_EQ(three.meta.config_hash, one.value().meta.config_hash);
    const std::optional<confstore::StartedEntry> entry = started(3);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).origin,
              confstore::Origin::ROLLBACK);
    EXPECT_EQ(entry.value_or(confstore::StartedEntry{}).rollback_of, 1U);
    EXPECT_NE(said().find("version 3"), std::string::npos) << said();
    EXPECT_EQ(tree_at(staging()), staged);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    // Again: back to version 2, the one active before 3.
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    EXPECT_EQ(active().number, 4U);
    EXPECT_EQ(tree_at(store() / "versions" / "4" / "tree"),
              tree_at(store() / "versions" / "2" / "tree"));
    EXPECT_EQ(started(4).value_or(confstore::StartedEntry{}).rollback_of, 2U);
}

// A version named on the command line, with the operator's comment; --json
// gives the outcome and the new version.
TEST_F(BootProcess, ANamedVersionIsRestored) {
    report_applied_at_first_wait();
    commit_tree("accept", "accept");
    commit_tree("warn", "accept");
    commit_tree("accept", "warn");
    ASSERT_EQ(rollback(1, "ana: back to the first", /*json=*/true), EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"({"command":"rollback","outcome":"applied",)"
                          R"("version":4,)"),
              std::string::npos)
        << said();
    const confstore::Version four = active();
    EXPECT_EQ(four.number, 4U);
    EXPECT_EQ(four.meta.comment, "ana: back to the first");
    EXPECT_EQ(tree_at(store() / "versions" / "4" / "tree"),
              tree_at(store() / "versions" / "1" / "tree"));
    EXPECT_EQ(started(4).value_or(confstore::StartedEntry{}).rollback_of, 1U);
}

// On a terminal a rollback asks, as a commit does, whether to go on (the
// question names the version it restores) and then the comment, which it
// offers an example for; only a yes and a comment go on (D-225).
TEST_F(BootProcess, OnlyAYesRollsBack) {
    report_applied_at_first_wait();
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana: one"),
        EXIT_OK)
        << said();
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("warn", "accept"), true, "ana: two"),
        EXIT_OK)
        << said();
    prompter().set_interactive(true);
    prompter().answer("n");
    ASSERT_EQ(rollback(std::nullopt, {}, false, /*confirm=*/false),
              EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U);
    const std::string first = prompter().questions().front();
    EXPECT_NE(first.find("Commit version 3 (config_id "), std::string::npos)
        << first;
    EXPECT_NE(first.find("), the tree of version 1 again: "), std::string::npos)
        << first;
    EXPECT_NE(said().find("not confirmed: nothing was committed"),
              std::string::npos)
        << said();
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    // A yes and no comment: nothing is taken in its place.
    prompter().answer("yes");
    prompter().answer("");
    ASSERT_EQ(rollback(std::nullopt, {}, false, /*confirm=*/false),
              EXIT_REFUSED)
        << said();
    EXPECT_NE(said().find("a rollback needs a comment: nothing was committed"),
              std::string::npos)
        << said();
    ASSERT_EQ(prompter().questions().size(), 3U);
    EXPECT_NE(prompter().questions()[2].find(
                  "name yourself under sudo; for example \"rollback to "
                  "version 1: <why>, <name>\"): "),
              std::string::npos)
        << prompter().questions()[2];
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    prompter().answer("yes");
    prompter().answer("rollback to version 1: pump 2 trips, ana");
    ASSERT_EQ(rollback(std::nullopt, {}, false, /*confirm=*/false), EXIT_OK)
        << said();
    EXPECT_EQ(prompter().questions().size(), 5U);
    EXPECT_EQ(active().number, 3U);
    EXPECT_EQ(active().meta.comment,
              "rollback to version 1: pump 2 trips, ana");
}

// The lead's correction (D-225): a change only a reload applies (here a
// comment line, the same tag set) keeps `config_hash` and is rolled back;
// only the same `config_id` is refused.
TEST_F(BootProcess, AReloadOnlyChangeIsRolledBack) {
    report_applied_at_first_wait();
    const conf::Files one = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_commit(one, true, "ana: one"), EXIT_OK) << said();
    conf::Files changed = one;
    changed.at("system.yaml") += "# second\n";
    ASSERT_EQ(stage_and_commit(changed, true, "ana: two"), EXIT_OK) << said();
    const Result<confstore::Store> opened =
        confstore::Store::open(store().string());
    ASSERT_TRUE(opened.ok());
    const Result<confstore::Version> first = opened.value().open_version(1);
    ASSERT_TRUE(first.ok());
    ASSERT_EQ(first.value().meta.config_hash, active().meta.config_hash);
    ASSERT_NE(first.value().meta.config_id, active().meta.config_id);
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    EXPECT_EQ(active().number, 3U);
    EXPECT_EQ(active().meta.config_id, first.value().meta.config_id);
    EXPECT_EQ(tree_at(store() / "versions" / "3" / "tree"),
              tree_at(store() / "versions" / "1" / "tree"));
    // The same tree again under another number: refused, nothing written.
    ASSERT_EQ(rollback(1), EXIT_REFUSED) << said();
    EXPECT_NE(said().find("version 1 holds the same configuration (config_id) "
                          "as the active version 3"),
              std::string::npos)
        << said();
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2", "3"}));
}

// The lead's case (D-225): a tree that today's checker refuses is not
// restored. Version 1 was accepted by a driver build that checked
// nothing; the one installed now refuses it in stage 7. Nothing is
// committed, the output says why, and `rechecked.tmp/` is gone.
TEST_F(BootProcess, ARollbackTodaysCheckerRefusesCommitsNothing) {
    const fs::path driver = context().driver_dir / "scada-drv-modbus";
    const fs::path checker = store().parent_path() / "checker";
    fs::rename(driver, checker);
    fs::copy_file("/bin/true", driver);
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("refuse", "accept"), true, "ana: one"),
        EXIT_INCOMPLETE)
        << said();
    fs::remove(driver);
    fs::rename(checker, driver);
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana: two"),
        EXIT_INCOMPLETE)
        << said();
    EXPECT_EQ(rollback(std::nullopt), EXIT_FAILED) << said();
    EXPECT_NE(said().find("error CF-650: no block plan for this channel"),
              std::string::npos)
        << said();
    EXPECT_NE(said().find("nothing was committed"), std::string::npos)
        << said();
    EXPECT_EQ(versions(), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(active().number, 2U);
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// scada-tagd's refusal record of the tag set `hash` in boot `boot`, as
// `--observe` reads it (13.5).
void write_refusal(const fs::path& path, const std::string& hash,
                   std::string_view boot) {
    std::ofstream(path, std::ios::trunc)
        << R"({"format":"scada-tagd-refused","format_version":"1",)"
        << R"("config_hash":")" << hash << R"(","boot_id":")" << boot
        << R"(","time_ms":"1764633600000","reason":"too small"})" << "\n";
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write |
                              fs::perms::group_read);
}

// The rule of 0.17 with a rollback (D-224, D-225): version 2, refused at
// boot, is switched back to 1; a rollback from 1 restores 2's tree as
// version 3, a new version, which is then a switch-back target although 2
// is not: version 4, refused at the next boot, goes back to 3.
TEST_F(BootProcess, ARollbackToAVersionRefusedAtBootIsATarget) {
    constexpr std::string_view FIRST_BOOT =
        "0f8fad5b-d9cb-469f-a165-70867728950e";
    constexpr std::string_view SECOND_BOOT =
        "1f8fad5b-d9cb-469f-a165-70867728950e";
    constexpr std::string_view THIRD_BOOT =
        "2f8fad5b-d9cb-469f-a165-70867728950e";
    const fs::path boot_id = store().parent_path() / "boot_id";
    context().refused.boot_id_path = boot_id.string();
    std::ofstream(boot_id) << FIRST_BOOT << "\n";
    const fs::path refused(context().refused.path);
    report_applied_at_first_wait();
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "accept"), true, "ana: one"),
        EXIT_OK)
        << said();
    // No report: version 2 ends incomplete, then scada-tagd refuses it at
    // boot.
    observer_clock().on_wait(std::function<void()>{});
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("warn", "accept"), true, "ana: two"),
        EXIT_INCOMPLETE)
        << said();
    reports().set_generation(std::nullopt);
    write_refusal(refused, active().meta.config_hash, FIRST_BOOT);
    ASSERT_EQ(observe(), BOOT_OK);
    ASSERT_EQ(active().number, 1U);
    // At the next boot, with no refusal: rolled back from the version the
    // switch back reached, to version 2, which ran before it.
    std::ofstream(boot_id, std::ios::trunc) << SECOND_BOOT << "\n";
    fs::remove(refused);
    report_applied_at_first_wait();
    // The question says that version 2 was refused at boot, when and why
    // (D-225); so does standard error with --confirm.
    const std::string refusal = "Version 2 was refused by scada-tagd at boot " +
                                std::string(FIRST_BOOT) +
                                " (2025-12-02T00:00:00.000Z), which " +
                                "switched back to version 1: ";
    prompter().set_interactive(true);
    prompter().answer("n");
    ASSERT_EQ(rollback(std::nullopt, {}, false, /*confirm=*/false),
              EXIT_REFUSED)
        << said();
    ASSERT_EQ(prompter().questions().size(), 1U);
    EXPECT_NE(prompter().questions()[0].find("  " + refusal), std::string::npos)
        << prompter().questions()[0];
    prompter().set_interactive(false);
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    EXPECT_NE(said().find("scadactl: " + refusal), std::string::npos) << said();
    EXPECT_EQ(active().number, 3U);
    EXPECT_EQ(tree_at(store() / "versions" / "3" / "tree"),
              tree_at(store() / "versions" / "2" / "tree"));
    EXPECT_EQ(started(3).value_or(confstore::StartedEntry{}).rollback_of, 2U);
    ASSERT_EQ(
        stage_and_commit(tree_checked_as("accept", "warn"), true, "ana: four"),
        EXIT_OK)
        << said();
    ASSERT_EQ(active().number, 4U);
    reports().set_generation(std::nullopt);
    std::ofstream(boot_id, std::ios::trunc) << THIRD_BOOT << "\n";
    write_refusal(refused, active().meta.config_hash, THIRD_BOOT);
    ASSERT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active().number, 3U);
}

// A power cut after any step of a rollback, then the next command's
// recovery: `active` names the version it named before or the new one,
// whose tree is the restored one's, whole; no `.tmp` and no
// `rechecked.tmp/` is left (13.4, 0.18). Each rollback goes on from where
// the one before left the store.
class RollbackPowerCut : public BootProcess {
protected:
    // The store recovered as the next command would.
    void recover_store() {
        const Result<confstore::Store> opened =
            confstore::Store::open(store().string());
        ASSERT_TRUE(opened.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            opened.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        const Result<confcommit::RecoveryReport> recovered =
            confcommit::recover(opened.value(), lock.value(),
                                test_support::NOW_MS, context().owner,
                                /*after_boot=*/false);
        ASSERT_TRUE(recovered.ok()) << recovered.status().message();
    }

    // A rollback cut after `crash` steps, then recovery: whether `active`
    // moved, to a new version with the tree of `previous`, the version
    // active before, which then becomes the one active before the new one.
    bool cut_rollback(std::size_t crash, confstore::VersionNumber& previous) {
        const confstore::Version before = active();
        const auto restored =
            tree_at(store() / "versions" / std::to_string(previous) / "tree");
        confcommit::test_support::CrashingOps cut(crash);
        context().ops = &cut;
        static_cast<void>(rollback(std::nullopt));
        context().ops = &confcommit::system_file_ops();
        // The systems review of PR 279: `rechecked.tmp/` left by a cut means
        // `active` has not moved, so the power-cut row of 13.4 holds.
        if (fs::exists(store() / "rechecked.tmp")) {
            ++rechecked_left_;
            EXPECT_EQ(active().number, before.number);
        }
        recover_store();
        expect_no_leftovers();
        const confstore::Version after = active();
        if (after.number == before.number) {
            return false;
        }
        EXPECT_GT(after.number, before.number);
        EXPECT_EQ(tree_at(store() / "versions" / std::to_string(after.number) /
                          "tree"),
                  restored);
        EXPECT_EQ(started(after.number)
                      .value_or(confstore::StartedEntry{})
                      .rollback_of,
                  previous);
        previous = before.number;
        return true;
    }

    // The cuts that left `rechecked.tmp/`.
    [[nodiscard]] std::size_t rechecked_left() const { return rechecked_left_; }

    // No temporary name in the store's root or in `versions/`.
    void expect_no_leftovers() {
        for (const fs::path& dir : {store(), store() / "versions"}) {
            for (const fs::directory_entry& entry :
                 fs::directory_iterator(dir)) {
                const std::string name = entry.path().filename().string();
                EXPECT_FALSE(name.ends_with(".tmp") || name.ends_with(".del"))
                    << entry.path();
            }
        }
    }

private:
    std::size_t rechecked_left_ = 0;
};

// The systems review of PR 279: the store's root is synced as soon as
// `rechecked.tmp/` is removed, before `active` is renamed, so that the disk
// never holds a moved `active` beside the copy. The removal's own sync,
// not a later one of the commit path.
void expect_removal_synced_before_active(const std::vector<std::string>& calls,
                                         const std::string& root) {
    const auto removal = std::ranges::find(calls, "remove rechecked.tmp");
    ASSERT_NE(removal, calls.end());
    ASSERT_NE(std::next(removal), calls.end());
    EXPECT_EQ(*std::next(removal), "sync " + root);
    const auto moved = std::find_if(removal, calls.end(), [](const auto& call) {
        return call.starts_with("rename ") && call.ends_with(" active");
    });
    EXPECT_NE(moved, calls.end());
}

// Some cuts come before `active` moves, some after; some leave the copy.
void expect_both_sides(std::size_t moved, std::size_t steps,
                       std::size_t rechecked_left) {
    EXPECT_GT(moved, 0U);
    EXPECT_LT(moved, steps);
    EXPECT_GT(rechecked_left, 0U);
}

TEST_F(RollbackPowerCut, ACutLeavesTheOldOrTheNewVersion) {
    report_applied_at_first_wait();
    commit_tree("accept", "accept");
    commit_tree("warn", "accept");
    confcommit::test_support::CrashingOps count;
    context().ops = &count;
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    const std::size_t steps = count.steps();
    expect_removal_synced_before_active(count.calls(),
                                        store().filename().string());
    // The copy of the tree, the version, `active`, the history: far more.
    constexpr std::size_t FEWEST_STEPS = 20;
    ASSERT_GT(steps, FEWEST_STEPS);
    // Version 3 (version 1's tree) is active, version 2 before it.
    confstore::VersionNumber previous = 2;
    std::size_t moved = 0;
    for (std::size_t crash = 0; crash < steps; ++crash) {
        SCOPED_TRACE(crash);
        moved += cut_rollback(crash, previous) ? 1U : 0U;
    }
    expect_both_sides(moved, steps, rechecked_left());
    // The next rollback, uncut, still works.
    ASSERT_EQ(rollback(std::nullopt), EXIT_OK) << said();
    expect_no_leftovers();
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

// The real scada-tagd on the store the commits write (decision D-227):
// what it reports is what the observer reads, through the tag library, as
// scadactl reads it. Validation gives no service uid 0 (CF-1005), so as
// root scada-tagd runs as a user of its own (not nobody, whose process
// count the validation child limits), with its directories and the
// store's group given to that user; otherwise as the test's user.
class RealTagd {
public:
    // The uid and gid of SCADA_TAGD_AS_USER_COMMAND.
    static constexpr std::uint32_t TAGD_USER = 65533;

    // Prepares the directories beside `store` and points `context`'s
    // users, reports, observer clock and refusal record at this scada-tagd.
    ::testing::AssertionResult prepare(Context& context,
                                       const fs::path& store) {
        const bool as_root = ::geteuid() == 0;
        uid_ = as_root ? TAGD_USER : ::geteuid();
        store_ = store;
        const fs::path root = store.parent_path();
        base_ = root / "shm";
        run_ = root / "run";
        const fs::path retain = root / "retain";
        for (const fs::path& dir : {base_, run_, retain}) {
            fs::create_directory(dir);
        }
        constexpr mode_t PRIVATE_DIR_MODE = 02750;
        if (::chmod(base_.c_str(), PRIVATE_DIR_MODE) != 0 ||
            ::chmod(retain.c_str(), PRIVATE_DIR_MODE) != 0) {
            return ::testing::AssertionFailure() << "chmod";
        }
        program_ = test::tagd::command_from("SCADA_TAGD_COMMAND", {});
        if (as_root) {
            constexpr mode_t OPEN_DIR_MODE = 0755;
            if (::chmod(root.c_str(), OPEN_DIR_MODE) != 0) {
                return ::testing::AssertionFailure() << "chmod " << root;
            }
            for (const fs::path& dir : {base_, run_, retain}) {
                if (::chown(dir.c_str(), TAGD_USER, TAGD_USER) != 0) {
                    return ::testing::AssertionFailure() << "chown " << dir;
                }
            }
            // The store's group, so that scada-tagd reads the versions.
            context.owner.gid = TAGD_USER;
            // As TAGD_USER, which may not reach the build tree.
            const std::optional<std::vector<std::string>> copied =
                test::tagd::with_copies_in(
                    root / "bin",
                    test::tagd::command_from("SCADA_TAGD_AS_USER_COMMAND", {}));
            if (!copied.has_value()) {
                return ::testing::AssertionFailure() << "copy to " << root;
            }
            program_ = *copied;
        }
        set_tagd_uid(context, uid_);
        return ::testing::AssertionSuccess();
    }

    // From now on the commits give the process `tagd` the uid `uid`.
    void set_tagd_uid(Context& context, std::uint32_t uid) {
        set_user(context, "scada-tagd", uid);
    }

    // From now on the commits give the service user `user` the uid `uid`.
    void set_user(Context& context, const std::string& user,
                  std::uint32_t uid) {
        overrides_.insert_or_assign(user, uid);
        std::map<std::string, std::uint32_t, std::less<>> users =
            conf::unit_users();
        for (const auto& [name, given] : overrides_) {
            users.insert_or_assign(name, given);
        }
        lookup_.emplace(users);
        context.users = &*lookup_;
    }

    // The observer reads this scada-tagd, on the system's clock.
    void observe_with(Context& context) {
        source_.emplace(confcommit::TagDatabasePlace{.base_dir = base_.string(),
                                                     .tagd_uid = uid_});
        context.reports = &*source_;
        context.observer_clock = &confcommit::system_observer_clock();
        context.refused.path = (run_ / "refused.json").string();
        context.refused.tagd_uid = uid_;
    }

    ::testing::AssertionResult start() {
        std::optional<test::tagd::RunningTagd> started =
            test::tagd::start_tagd_from(
                program_,
                {"--store", store_.string(), "--run-dir", run_.string()},
                base_.string(), test::tagd::QUIET_WATCHDOG, {});
        if (!started.has_value()) {
            return ::testing::AssertionFailure() << "scada-tagd did not start";
        }
        tagd_.emplace(std::move(*started));
        return ::testing::AssertionSuccess();
    }

    void stop() {
        if (tagd_.has_value()) {
            test::tagd::stop(*tagd_);
            tagd_.reset();
        }
    }

    [[nodiscard]] std::uint32_t uid() const { return uid_; }
    [[nodiscard]] fs::path refused() const { return run_ / "refused.json"; }
    [[nodiscard]] const fs::path& base() const { return base_; }
    [[nodiscard]] fs::path retain() const {
        return store_.parent_path() / "retain";
    }
    // Only after `start()` succeeded.
    [[nodiscard]] test::tagd::RunningTagd& running() {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): see above
        return *tagd_;
    }

    // scada-tagd's report, as the observer reads it.
    [[nodiscard]] confcommit::ProcessReading report() const {
        confcommit::TagReportSource source(
            {.base_dir = base_.string(), .tagd_uid = uid_});
        return source.read("tagd");
    }

private:
    std::uint32_t uid_ = 0;
    std::vector<std::string> program_;
    std::optional<conf::FixedUidLookup> lookup_;
    std::map<std::string, std::uint32_t, std::less<>> overrides_;
    std::optional<confcommit::TagReportSource> source_;
    std::optional<test::tagd::RunningTagd> tagd_;
    fs::path store_;
    fs::path base_;
    fs::path run_;
};

// Commits with the real scada-tagd running from before the first one. The
// tree has no channel, so scada-tagd is the one process the apply waits
// for.
class CommitWithTagd : public CommitProcess {
protected:
    void SetUp() override {
        CommitProcess::SetUp();
        ASSERT_TRUE(tagd_.prepare(context(), store()));
        tagd_.observe_with(context());
        // Started before the first commit: it waits for `active`.
        ASSERT_TRUE(tagd_.start());
        ASSERT_TRUE(
            test::tagd::logs(tagd_.running(), "no active configuration"));
    }

    void TearDown() override {
        tagd_.stop();
        CommitProcess::TearDown();
    }

    [[nodiscard]] test::tagd::RunningTagd& tagd() { return tagd_.running(); }
    [[nodiscard]] RealTagd& real_tagd() { return tagd_; }

    // `one` is the only version and still `active`; scada-tagd reports its
    // config_id with state 1 from `gen-1` and changed no generation.
    [[nodiscard]] ::testing::AssertionResult still_running(
        const confstore::Version& one) {
        const std::optional<std::uint64_t> one_id =
            confcommit::config_id_tag(one.meta.config_id);
        const confcommit::ProcessReading report = tagd_.report();
        std::error_code error;
        const std::string current =
            fs::read_symlink(tagd_.base() / "current", error).string();
        if (versions() != std::vector<std::string>{"1"} ||
            active().meta.config_id != one.meta.config_id ||
            !one_id.has_value() || report.config_id != one_id ||
            report.config_state != confcommit::STATE_APPLIED ||
            current != "gen-1" ||
            tagd().child.err().find("generation changed") !=
                std::string::npos) {
            return ::testing::AssertionFailure()
                   << "the running configuration changed; current " << current
                   << "\n"
                   << tagd().child.err();
        }
        return ::testing::AssertionSuccess();
    }

private:
    RealTagd tagd_;
};

// The first commit builds scada-tagd's generation; a second one that keeps
// the tag set is a reload, which scada-tagd reports at once (13.5): both
// end applied, exit 0, not incomplete.
TEST_F(CommitWithTagd, AReloadWithARealScadaTagdIsApplied) {
    const conf::Files first{{"system.yaml", std::string(conf::SYSTEM)}};
    ASSERT_EQ(stage_and_commit(first, true, "ana: first", /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said();
    // Ready once it built the generation of the first `active`.
    EXPECT_TRUE(test::tagd::receives(tagd().listener, "READY=1"));
    const std::string first_hash = active().meta.config_hash;

    // Another unit name: another config_id, the same tag set.
    std::string renamed(conf::SYSTEM);
    const std::string_view old_name = "Test unit";
    renamed.replace(renamed.find(old_name), old_name.size(), "Other unit");
    ASSERT_EQ(stage_and_commit({{"system.yaml", renamed}}, true, "ana: rename",
                               /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_EQ(active().meta.config_hash, first_hash);
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("kind":"reload")"), std::string::npos) << said();
}

// A commit that changes the tag set is a generation change that a real
// scada-tagd makes while it runs (13.5 G2, D-228): applied, exit 0, not
// incomplete. A heartbeat check of another length changes the tag set.
TEST_F(CommitWithTagd, ATagSetChangeWithARealScadaTagdIsApplied) {
    const conf::Files first{{"system.yaml", std::string(conf::SYSTEM)}};
    ASSERT_EQ(stage_and_commit(first, true, "ana: first", /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_TRUE(test::tagd::receives(tagd().listener, "READY=1"));
    const std::string first_hash = active().meta.config_hash;

    const std::string faster =
        std::string(conf::SYSTEM) + "data_plane: { heartbeat_check_ms: 200 }\n";
    ASSERT_EQ(stage_and_commit({{"system.yaml", faster}}, true, "ana: faster",
                               /*json=*/true),
              EXIT_OK)
        << said();
    EXPECT_NE(active().meta.config_hash, first_hash);
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
    EXPECT_TRUE(test::tagd::logs(tagd(), "generation changed"));
}

// #102's acceptance, "a rollback restores the previous tree and its
// generation", with a real scada-tagd: after a restart commit (another tag
// set), a rollback to the version before is another change while running
// (D-228). scada-tagd builds the next generation from the earlier tag set
// and reports the new version's config_id, which is the earlier one's,
// with state 1.
TEST_F(CommitWithTagd, ARollbackToTheEarlierTagSetRestoresItsGeneration) {
    const conf::Files first{{"system.yaml", std::string(conf::SYSTEM)}};
    ASSERT_EQ(stage_and_commit(first, true, "ana: first"), EXIT_OK) << said();
    ASSERT_TRUE(test::tagd::receives(tagd().listener, "READY=1"));
    const confstore::Version one = active();
    const std::string faster =
        std::string(conf::SYSTEM) + "data_plane: { heartbeat_check_ms: 200 }\n";
    ASSERT_EQ(stage_and_commit({{"system.yaml", faster}}, true, "ana: faster"),
              EXIT_OK)
        << said();
    ASSERT_NE(active().meta.config_hash, one.meta.config_hash);

    ASSERT_EQ(rollback(std::nullopt, "ana: roll back", /*json=*/true), EXIT_OK)
        << said();
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said();
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
    const confstore::Version three = active();
    EXPECT_EQ(three.number, 3U);
    EXPECT_EQ(three.meta.config_hash, one.meta.config_hash);
    EXPECT_EQ(three.meta.config_id, one.meta.config_id);
    EXPECT_EQ(tree_at(store() / "versions" / "3" / "tree"),
              tree_at(store() / "versions" / "1" / "tree"));
    const std::uint64_t three_id =
        confcommit::config_id_tag(three.meta.config_id).value_or(0);
    ASSERT_NE(three_id, 0U);
    EXPECT_EQ(real_tagd().report().config_id, three_id);
    EXPECT_EQ(real_tagd().report().config_state, confcommit::STATE_APPLIED);
    std::error_code error;
    EXPECT_EQ(fs::read_symlink(real_tagd().base() / "current", error).string(),
              "gen-3");
}

// A system.yaml with an unknown key inside the `time:` mapping of line 2,
// so that the column is not 1, and the place a diagnostic gives for it,
// `system.yaml:<line>:<column>: error CF-201: `, taken from the text.
struct MisplacedKey {
    std::string text;
    std::string place;
};

MisplacedKey unknown_key_in_system() {
    MisplacedKey bad{.text = std::string(conf::SYSTEM), .place = {}};
    constexpr std::string_view SYNC = "sync: { mode: none }";
    const std::size_t sync_at = bad.text.find(SYNC);
    if (sync_at == std::string::npos) {
        return bad;  // the place stays empty: the test fails
    }
    bad.text.insert(sync_at + SYNC.size(), ", bogus_key: 1");
    const std::size_t key = bad.text.find("bogus_key");
    std::size_t line = 1;
    std::size_t line_start = 0;
    for (std::size_t i = 0; i < key; ++i) {
        if (bad.text[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    bad.place = "system.yaml:" + std::to_string(line) + ":" +
                std::to_string(key - line_start + 1) + ": error CF-201: ";
    return bad;
}

// #102's acceptance, "invalid configuration is rejected with its file and
// line, and the running configuration is unchanged", end to end with a
// real scada-tagd: a tree with an unknown key on line 2, column 50 of
// system.yaml, committed over a running version, is refused with that
// place, commits nothing, and leaves `active`, scada-tagd's generation and
// its report as they were.
TEST_F(CommitWithTagd,
       AnInvalidTreeIsRejectedWithItsFileAndLineAndChangesNothing) {
    const conf::Files first{{"system.yaml", std::string(conf::SYSTEM)}};
    ASSERT_EQ(stage_and_commit(first, true, "ana: first"), EXIT_OK) << said();
    ASSERT_TRUE(test::tagd::receives(tagd().listener, "READY=1"));
    const confstore::Version one = active();

    const MisplacedKey bad = unknown_key_in_system();
    ASSERT_EQ(bad.place, "system.yaml:2:50: error CF-201: ") << bad.text;
    EXPECT_EQ(stage_and_commit({{"system.yaml", bad.text}}, true, "ana: bad"),
              EXIT_FAILED)
        << said();
    EXPECT_NE(said().find(bad.place + "unknown key \"bogus_key\""),
              std::string::npos)
        << said();
    EXPECT_NE(said().find("nothing was committed"), std::string::npos)
        << said();
    EXPECT_TRUE(still_running(one));
}

// A tag set the running scada-tagd refuses (it names another user for
// scada-tagd): scada-tagd keeps its generation and reports state 2, the
// command switches `active` back and reports the apply failed (13.5, G2
// refused).
TEST_F(CommitWithTagd, ATagSetARealScadaTagdRefusesIsSwitchedBack) {
    const conf::Files first{{"system.yaml", std::string(conf::SYSTEM)}};
    ASSERT_EQ(stage_and_commit(first, true, "ana: first"), EXIT_OK) << said();
    EXPECT_TRUE(test::tagd::receives(tagd().listener, "READY=1"));

    real_tagd().set_tagd_uid(context(), real_tagd().uid() + 1);
    std::string renamed(conf::SYSTEM);
    const std::string_view old_name = "Test unit";
    renamed.replace(renamed.find(old_name), old_name.size(), "Other unit");
    EXPECT_EQ(stage_and_commit({{"system.yaml", renamed}}, true, "ana: two",
                               /*json=*/true),
              EXIT_FAILED)
        << said();
    real_tagd().set_tagd_uid(context(), real_tagd().uid());
    EXPECT_NE(said().find(R"("outcome":"failed")"), std::string::npos)
        << said();
    EXPECT_EQ(active().number, 1U);
    EXPECT_TRUE(test::tagd::logs(tagd(), "is refused; the generation is kept"));
    EXPECT_FALSE(fs::exists(real_tagd().refused()));
}

// `--observe` at boot with the real scada-tagd (13.5, "G2 refused with no
// generation"; D-227): scada-tagd refuses the tag set of `active` with no
// generation to keep and records it; `--observe` takes the record,
// switches back to the version before, and scada-tagd builds that one.
class BootWithTagd : public BootProcess {
protected:
    void SetUp() override {
        BootProcess::SetUp();
        ASSERT_TRUE(tagd_.prepare(context(), store()));
    }

    void TearDown() override {
        tagd_.stop();
        BootProcess::TearDown();
    }

    [[nodiscard]] RealTagd& tagd() { return tagd_; }

private:
    RealTagd tagd_;
};

TEST_F(BootWithTagd, ATagSetRefusedAtBootIsSwitchedBackFromTheRealRecord) {
    const conf::Files tree{{"system.yaml", std::string(conf::SYSTEM)}};
    report_applied_at_first_wait();
    ASSERT_EQ(stage_and_commit(tree, true, "ana: one"), EXIT_OK) << said();
    // Version 2 names another user for scada-tagd, so scada-tagd refuses
    // its tag set; no report, so it ends incomplete.
    tagd().set_tagd_uid(context(), tagd().uid() + 1);
    std::string renamed(conf::SYSTEM);
    const std::string_view old_name = "Test unit";
    renamed.replace(renamed.find(old_name), old_name.size(), "Other unit");
    observer_clock().on_wait(std::function<void()>{});
    ASSERT_EQ(stage_and_commit({{"system.yaml", renamed}}, true, "ana: two"),
              EXIT_INCOMPLETE)
        << said();
    ASSERT_EQ(active().number, 2U);

    // The boot, with the unit's own users again: no generation;
    // scada-tagd refuses version 2, records it and reports readiness, after
    // which --observe runs.
    tagd().set_tagd_uid(context(), tagd().uid());
    tagd().observe_with(context());
    ASSERT_TRUE(tagd().start());
    ASSERT_TRUE(test::tagd::receives(tagd().running().listener, "READY=1"));
    ASSERT_TRUE(fs::exists(tagd().refused()));
    const std::size_t from = tagd().running().child.err().size();
    ASSERT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active().number, 1U);

    // scada-tagd follows the switch back: it removes the record and builds
    // version 1, and reports it.
    ASSERT_TRUE(
        test::tagd::logs(tagd().running(), "configuration reported", from));
    EXPECT_FALSE(fs::exists(tagd().refused()));
    EXPECT_EQ(tagd().report().config_id,
              confcommit::config_id_tag(active().meta.config_id));
    EXPECT_EQ(tagd().report().config_state, confcommit::STATE_APPLIED);
}

// Tag database conformance test 21 end to end (decisions D-266, D-293): a
// commit that changes the tag set, through the real commit and its
// observer, with the real scada-tagd following the store (D-228) and the
// real scada-drv-modbus on two channels, checked by its own `--check` in
// stage 7 and polling scada-modbus-sim. Validation refuses a loopback host
// (CF-622), so the channels name documentation addresses, and the test runs
// in a network namespace of its own where those addresses are on `lo` and
// the simulator listens on them: nothing in the product is pointed
// elsewhere. The 5 s are the product's own measures: the observer's against
// `data_plane.generation_change_limit` (`applied`, not `late`), and the
// driver's DURATION_MS from its RETIRING. Every wait is on a condition with
// a time limit.
using test::ChildProcess;

class EndToEndChange : public CommitProcess {
protected:
    // The uid the driver runs as, in scada-tagd's group.
    static constexpr std::uint32_t DRIVER_USER = 65532;
    // The values the simulator holds in holding register 1 of unit 1, one
    // per line and each different, so a channel that read the other's
    // device would show.
    static constexpr std::array<std::uint16_t, 2> SIM_VALUES{1234, 4321};
    // The tag of each line's point `flow`.
    static constexpr std::array<std::string_view, 2> FLOWS{"ps1.m1.flow",
                                                           "ps1.m2.flow"};
    // The driver's process in the tag set.
    static constexpr std::string_view DRIVER = "drv-modbus";
    // The channels and the hosts they name (RFC 5737), one each.
    static constexpr std::array<std::string_view, 2> CHANNELS{"line_a",
                                                              "line_b"};
    static constexpr std::array<std::string_view, 2> HOSTS{"192.0.2.10",
                                                           "192.0.2.11"};

    // Into the namespace before the fixture exists: its temporary
    // directory starts a cleaner process, and every process inherits the
    // namespace of the thread that starts it. A kernel that refuses root
    // a namespace ends the program as skipped here, before any test, so a
    // skip never hides a failure. Without root SetUp fails.
    static void SetUpTestSuite() {
        if (::geteuid() == 0) {
            suite_network = std::make_unique<test::PrivateNetwork>(HOSTS);
            test::exit_as_skipped_if_not_permitted(*suite_network);
        }
    }

    // Out of it once the fixture and every process are gone; nothing may
    // be left in it.
    static void TearDownTestSuite() {
        if (!suite_network) {
            return;
        }
        const bool entered =
            suite_network->entry() == test::NetworkEntry::ENTERED;
        const test::NamespaceId suite_id = suite_network->id();
        suite_network.reset();
        if (entered) {
            EXPECT_FALSE(test::network_in_use(suite_id))
                << "a process is left in the test's network namespace";
        }
    }

    void SetUp() override {
        // Validation gives each service a uid of its own (CF-1005): the
        // driver and scada-tagd run as two users, which needs root.
        ASSERT_TRUE(in_the_suite_network());
        CommitProcess::SetUp();
        // Stage 7 runs the real driver's check mode (13.1), not the test
        // checker.
        const fs::path bin = context().driver_dir;
        fs::copy_file(from_environment("SCADA_DRV_MODBUS_EXECUTABLE"),
                      bin / "scada-drv-modbus",
                      fs::copy_options::overwrite_existing);
        ASSERT_TRUE(tagd_.prepare(context(), store()));
        tagd_.set_user(context(), "scada-" + std::string(DRIVER), DRIVER_USER);
        tagd_.observe_with(context());
        ASSERT_TRUE(tagd_.start());
        ASSERT_TRUE(
            test::tagd::logs(tagd_.running(), "no active configuration"));
        ASSERT_TRUE(start_sim());
    }

    // The simulator, a listener per channel on its host and port 502, each
    // with unit 1 holding its SIM_VALUES; it has said it is ready.
    ::testing::AssertionResult start_sim() {
        const fs::path map = store().parent_path() / "sim.map";
        {
            std::ofstream out(map);
            for (std::size_t i = 0; i < CHANNELS.size(); ++i) {
                out << "device " << CHANNELS.at(i) << " 1\n"
                    << "set " << CHANNELS.at(i) << " 1 holding 1 "
                    << SIM_VALUES.at(i) << "\n";
            }
        }
        std::vector<std::string> args{"--map", map.string()};
        for (std::size_t i = 0; i < CHANNELS.size(); ++i) {
            args.insert(args.end(),
                        {"--listen", std::string(CHANNELS.at(i)) + ":" +
                                         std::string(HOSTS.at(i)) + ":502"});
        }
        std::optional<ChildProcess> sim = ChildProcess::start(
            test::tagd::command_from("SCADA_MODBUS_SIM_COMMAND", args));
        if (!sim) {
            return ::testing::AssertionFailure()
                   << "the simulator did not start";
        }
        if (!sim->wait_for_output(
                [](std::string_view out) {
                    return out.find("ready\n") != std::string_view::npos;
                },
                test::tagd::WAIT_LIMIT)) {
            return ::testing::AssertionFailure()
                   << "the simulator is not ready: " << sim->out()
                   << sim->err();
        }
        sim_.emplace(std::move(*sim));
        return ::testing::AssertionSuccess();
    }

    void TearDown() override {
        if (driver_.has_value()) {
            static_cast<void>(driver_->send_signal(SIGKILL));
        }
        if (sim_.has_value()) {
            static_cast<void>(sim_->send_signal(SIGKILL));
        }
        // Reaped here, before the suite leaves the namespace.
        driver_.reset();
        sim_.reset();
        tagd_.stop();
        CommitProcess::TearDown();
    }

    // The tree: two Modbus TCP channels of one meter each, at HOSTS on the
    // default port 502, whose point `flow` is retained; `extra` adds a
    // manual tag, which changes the tag set.
    static conf::Files tree(bool extra) {
        std::string tags =
            "tags:\n"
            "  - { name: ps1.sp, type: manual, value_type: float64, area: ps1 "
            "}\n";
        if (extra) {
            tags +=
                "  - { name: ps1.extra, type: manual, value_type: bool, area: "
                "ps1 }\n";
        }
        const auto channel = [](std::string_view name, std::string_view host,
                                std::string_view device) {
            return "channel:\n  name: " + std::string(name) +
                   "\n  type: tcp\n  host: " + std::string(host) +
                   "\n  poll_groups:\n    fast: { period: 200ms, priority: 1 "
                   "}\ndevices:\n  - { name: " +
                   std::string(device) + ", template: meter_t, unit_id: 1 }\n";
        };
        return {
            {"system.yaml",
             "unit: { id: site-0042, name: Test unit }\n"
             "time: { timezone: Etc/UTC, sync: { mode: none } }\n"},
            {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
            {"templates/meter_t.yaml",
             "template: meter_t\nprotocol: modbus\npoints:\n"
             "  - { name: flow, address: { table: holding, register: 1, type: "
             "uint16 }, poll_group: fast, retain: true }\n"},
            {"drivers/modbus/line_a.yaml",
             channel(CHANNELS[0], HOSTS[0], "ps1.m1")},
            {"drivers/modbus/line_b.yaml",
             channel(CHANNELS[1], HOSTS[1], "ps1.m2")},
            {"tags/site.yaml", tags},
        };
    }

    // The real scada-drv-modbus on the store, as DRIVER_USER in
    // scada-tagd's group.
    ::testing::AssertionResult start_driver() {
        const std::vector<std::string> args{
            "--store",      store().string(),
            "--base-dir",   tagd_.base().string(),
            "--retain-dir", tagd_.retain().string(),
            "--tagd-uid",   std::to_string(tagd_.uid())};
        // As DRIVER_USER, which may not reach the build tree.
        const std::optional<std::vector<std::string>> command =
            test::tagd::with_copies_in(
                real_tagd().base().parent_path() / "bin",
                test::tagd::command_from("SCADA_DRV_AS_USER_COMMAND", args));
        if (!command.has_value()) {
            return ::testing::AssertionFailure() << "the driver was not copied";
        }
        std::optional<ChildProcess> driver = ChildProcess::start(*command);
        if (!driver.has_value()) {
            return ::testing::AssertionFailure() << "the driver did not start";
        }
        driver_.emplace(std::move(*driver));
        return ::testing::AssertionSuccess();
    }

    // The driver has logged `line` `times` times.
    ::testing::AssertionResult driver_logs(std::string_view line,
                                           std::size_t times = 1) {
        if (driver().wait_for_error(
                [&](std::string_view err) {
                    std::size_t count = 0;
                    for (std::size_t at = err.find(line);
                         at != std::string_view::npos;
                         at = err.find(line, at + line.size())) {
                        ++count;
                    }
                    return count >= times;
                },
                test::tagd::WAIT_LIMIT)) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "fewer than " << times << " "
                                             << line << ": " << driver().err();
    }

    [[nodiscard]] ChildProcess& driver() {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): only after start_driver() succeeded
        return *driver_;
    }
    [[nodiscard]] RealTagd& real_tagd() { return tagd_; }

    // As root, in the suite's namespace, which it entered.
    static ::testing::AssertionResult in_the_suite_network() {
        if (::geteuid() != 0) {
            return ::testing::AssertionFailure()
                   << "run with sudo ctest --preset root";
        }
        if (!suite_network) {
            return ::testing::AssertionFailure() << "no suite namespace";
        }
        if (suite_network->entry() != test::NetworkEntry::ENTERED) {
            return ::testing::AssertionFailure() << suite_network->why();
        }
        return ::testing::AssertionSuccess();
    }

    // Each line's point reads its own line's value, GOOD.
    [[nodiscard]] ::testing::AssertionResult each_line_reads_its_own() const {
        for (std::size_t i = 0; i < FLOWS.size(); ++i) {
            const ::testing::AssertionResult read =
                reads_good(FLOWS.at(i), SIM_VALUES.at(i));
            if (!read) {
                return read;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Whether `tag` reads GOOD, not stale, with `expected` before the wait
    // limit, through an observer context of the test; each wait between
    // reads is for the driver's next change, at most 50 ms.
    [[nodiscard]] ::testing::AssertionResult reads_good(
        std::string_view tag, std::uint64_t expected) const {
        const std::string base = tagd_.base().string();
        const scada_attach_opts options{.base_dir = base.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{tagd_.uid()}};
        scada_ctx* raw_ctx = nullptr;
        if (scada_tag_observe_opts(&options, &raw_ctx) != SCADA_OK) {
            return ::testing::AssertionFailure() << "cannot observe";
        }
        const std::unique_ptr<scada_ctx, decltype(&scada_tag_detach)> ctx(
            raw_ctx, &scada_tag_detach);
        const std::string name(tag);
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        if (scada_tag_resolve(ctx.get(), name.c_str(), &handle) != SCADA_OK) {
            return ::testing::AssertionFailure() << "no tag " << name;
        }
        scada_sub* raw_sub = nullptr;
        const std::string owner(DRIVER);
        if (scada_sub_open(ctx.get(), owner.c_str(), &raw_sub) != SCADA_OK) {
            return ::testing::AssertionFailure() << "cannot subscribe";
        }
        const std::unique_ptr<scada_sub, decltype(&scada_sub_close)> sub(
            raw_sub, &scada_sub_close);
        constexpr int CHANGE_WAIT_MS = 50;
        scada_value value{};
        const auto end =
            std::chrono::steady_clock::now() + test::tagd::WAIT_LIMIT;
        while (std::chrono::steady_clock::now() < end) {
            // TD 11.4 step 5: before each read the observer looks again for
            // missing regions; scada_sub_next looks only while its own ring
            // is missing (#514). Its answer is not judged here.
            scada_status status{};
            static_cast<void>(scada_tag_status(ctx.get(), &status));
            // A busy read (the owner mid-write) is no answer: wait for the
            // next change.
            if (scada_tag_read(ctx.get(), handle, &value) == SCADA_OK &&
                value.quality == SCADA_QUALITY_GOOD &&
                (value.quality_flags & SCADA_FLAG_STALE) == 0 &&
                value.value == expected) {
                return ::testing::AssertionSuccess();
            }
            scada_change change{};
            static_cast<void>(
                scada_sub_next(sub.get(), &change, CHANGE_WAIT_MS));
        }
        return ::testing::AssertionFailure()
               << name << " is not GOOD with " << expected << ": quality "
               << int{value.quality} << ", value " << value.value;
    }

    // `process`'s report, as the observer reads it.
    [[nodiscard]] confcommit::ProcessReading report_of(
        std::string_view process) const {
        confcommit::TagReportSource source(
            {.base_dir = tagd_.base().string(), .tagd_uid = tagd_.uid()});
        return source.read(std::string(process));
    }

private:
    // The suite's namespace; set in SetUpTestSuite, before any process.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): the suite's one namespace, from SetUpTestSuite to TearDownTestSuite
    static inline std::unique_ptr<test::PrivateNetwork> suite_network;
    RealTagd tagd_;
    std::optional<ChildProcess> sim_;
    std::optional<ChildProcess> driver_;
};

// The value of `key` in the `index`th line of `text` that holds `marker`
// (0 for the first), written `KEY="value"` or `"key":value`; an empty
// string if there is no such line or key.
std::string value_in(std::string_view text, std::string_view marker,
                     std::size_t index, std::string_view key) {
    std::size_t found_at = 0;
    for (std::size_t seen = 0;; ++seen) {
        found_at = text.find(marker, found_at);
        if (found_at == std::string_view::npos) {
            return {};
        }
        if (seen == index) {
            break;
        }
        found_at += marker.size();
    }
    const std::size_t begin = text.rfind('\n', found_at);
    const std::size_t end = text.find('\n', found_at);
    const std::size_t from_line =
        begin == std::string_view::npos ? 0 : begin + 1;
    const std::string_view line = text.substr(
        from_line, end == std::string_view::npos ? std::string_view::npos
                                                 : end - from_line);
    for (const std::string& form :
         {std::string(key) + "=\"", "\"" + std::string(key) + "\":"}) {
        const std::size_t found = line.find(form);
        if (found == std::string_view::npos) {
            continue;
        }
        const std::size_t from = found + form.size();
        std::size_t stop = from;
        while (stop < line.size() && line[stop] != '"' && line[stop] != ',' &&
               line[stop] != '}') {
            ++stop;
        }
        return std::string(line.substr(from, stop - from));
    }
    return {};
}

TEST_F(EndToEndChange, Conformance21ACommitOfANewTagSetCompletesWithin5s) {
    constexpr std::uint64_t LIMIT_MS = 5000;
    constexpr std::string_view RETAINED = R"(MESSAGE_ID="driver-retained")";
    ASSERT_TRUE(start_driver());
    ASSERT_EQ(stage_and_commit(tree(false), true, "ana: first", /*json=*/true),
              EXIT_OK)
        << said() << driver().err();
    ASSERT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said() << driver().err();
    // Ready once it built the generation of the first `active`.
    ASSERT_TRUE(
        test::tagd::receives(real_tagd().running().listener, "READY=1"));
    ASSERT_TRUE(driver_logs(R"(MESSAGE_ID="driver-running")"));
    ASSERT_TRUE(driver_logs(RETAINED));
    const std::string first_hash = active().meta.config_hash;

    ASSERT_EQ(stage_and_commit(tree(true), true, "ana: extra", /*json=*/true),
              EXIT_OK)
        << said() << driver().err();
    EXPECT_NE(active().meta.config_hash, first_hash);
    EXPECT_NE(said().find(R"("kind":"restart")"), std::string::npos) << said();
    // (i) the observer's measure, from the rename of `active` (G5).
    EXPECT_NE(said().find(R"("outcome":"applied")"), std::string::npos)
        << said() << driver().err();
    const std::string elapsed = value_in(said(), "elapsed_ms", 0, "elapsed_ms");
    ASSERT_FALSE(elapsed.empty()) << said();
    EXPECT_LE(std::stoull(elapsed), LIMIT_MS);
    // (ii) the driver's measure, from its RETIRING.
    constexpr std::string_view CHANGED =
        R"(MESSAGE_ID="driver-generation-changed")";
    ASSERT_TRUE(driver_logs(CHANGED));
    const std::string took =
        value_in(driver().err(), CHANGED, 0, "DURATION_MS");
    ASSERT_FALSE(took.empty()) << driver().err();
    EXPECT_LE(std::stoull(took), LIMIT_MS);
    std::cout << "commit elapsed_ms=" << elapsed
              << " driver DURATION_MS=" << took << " limit_ms=" << LIMIT_MS
              << "\n";
    RecordProperty("commit_elapsed_ms", elapsed);
    RecordProperty("driver_duration_ms", took);
    // (iii) every process of the new generation reports the new config_id
    // with state 1, and `current` names the new generation.
    const std::uint64_t new_id =
        confcommit::config_id_tag(active().meta.config_id).value_or(0);
    ASSERT_NE(new_id, 0U);
    EXPECT_EQ(real_tagd().report().config_id, new_id);
    EXPECT_EQ(real_tagd().report().config_state, confcommit::STATE_APPLIED);
    EXPECT_EQ(report_of(DRIVER).config_id, new_id);
    EXPECT_EQ(report_of(DRIVER).config_state, confcommit::STATE_APPLIED);
    std::error_code error;
    EXPECT_EQ(fs::read_symlink(real_tagd().base() / "current", error).string(),
              "gen-2");
    // (iv) the attach to the new generation restored the retained values
    // of the one left, none by a FINAL wait that ran out.
    ASSERT_TRUE(driver_logs(RETAINED, 2));
    const std::string restored =
        value_in(driver().err(), RETAINED, 1, "VALUES_RESTORED");
    EXPECT_FALSE(restored.empty()) << driver().err();
    EXPECT_NE(restored, "0") << driver().err();
    EXPECT_EQ(value_in(driver().err(), RETAINED, 1, "FINAL_WAITS_EXPIRED"),
              "0");
    // (v) scada-tagd removes the generation left.
    EXPECT_TRUE(
        test::tagd::logs(real_tagd().running(), "retired generation removed"));
    // Each channel reads its own device: the two lines hold different
    // values, and each point reads its own line's.
    EXPECT_TRUE(each_line_reads_its_own());
}

}  // namespace
}  // namespace scada::confctl
