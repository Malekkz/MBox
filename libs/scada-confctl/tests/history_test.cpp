// `scadactl config history` and the refusals of `config rollback` before
// any child runs (configuration schemas 13.2; decision D-225): the text
// and JSON forms, the version a rollback restores by default, and each
// refusal, which writes nothing. The rollback itself, with real children,
// is in validate_process_test.cpp.

#include "commit_fixture.h"
#include "confctl_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/history.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confctl {
namespace {

namespace fs = std::filesystem;
using confstore::ApplyKind;
using confstore::ApplyState;
using confstore::HistoryEntry;
using confstore::Origin;
using confstore::ResultEntry;
using confstore::StartedEntry;
using confstore::SwitchBackEntry;
using test_support::ConfctlFixture;
using test_support::NOW_MS;

constexpr std::int64_t MINUTE_MS = 60'000;
constexpr std::uint32_t ANA_UID = 1001;
// A result's time past its commit's minute, a process's time and tagd's uid.
constexpr std::int64_t RESULT_AFTER_MS = 1'250;
constexpr std::uint64_t TAGD_ELAPSED_MS = 1200;
constexpr std::uint32_t TAGD_UID = 900;

StartedEntry started(confstore::VersionNumber version,
                     std::optional<confstore::VersionNumber> parent,
                     std::string comment, std::int64_t minute) {
    StartedEntry entry;
    entry.version = version;
    entry.parent = parent;
    entry.author = {ANA_UID, "ana"};
    entry.time_ms = NOW_MS + minute * MINUTE_MS;
    entry.comment = std::move(comment);
    entry.kind = ApplyKind::RELOAD;
    return entry;
}

ResultEntry result(confstore::VersionNumber version, ApplyState state,
                   std::int64_t minute) {
    ResultEntry entry;
    entry.version = version;
    entry.time_ms = NOW_MS + minute * MINUTE_MS + RESULT_AFTER_MS;
    entry.result = state;
    return entry;
}

// A history with each kind of item: a result whose `started` entry has
// rotated out (1), a refused G2 switched back (2), a version refused at
// boot (3) and a rollback to it with no result yet (4).
std::vector<HistoryEntry> every_kind() {
    std::vector<HistoryEntry> entries;
    entries.emplace_back(result(1, ApplyState::APPLIED, 0));
    StartedEntry two = started(2, 1, "ana: pump limits", 1);
    two.kind = ApplyKind::RESTART;
    two.not_installed = {"alarm", "api"};
    two.warnings = {"warning CW-712: a", "warning CW-712: b"};
    two.warnings_omitted = 1;
    entries.emplace_back(two);
    ResultEntry failed = result(2, ApplyState::FAILED, 1);
    failed.after_restart = true;
    failed.switched_back_to = 1;
    failed.reports = {
        {.process = "tagd", .elapsed_ms = TAGD_ELAPSED_MS, .config_state = 2},
        {.process = "io", .elapsed_ms = {}, .config_state = {}}};
    entries.emplace_back(failed);
    entries.emplace_back(started(3, 1, "ben: \"line 2\"", 2));
    entries.emplace_back(result(3, ApplyState::INCOMPLETE, 2));
    entries.emplace_back(
        SwitchBackEntry{.refused = 3,
                        .target = 1,
                        .time_ms = NOW_MS + 3 * MINUTE_MS,
                        .boot_id = "0f8fad5b-d9cb-469f-a165-70867728950e",
                        .reason = "too small"});
    StartedEntry four = started(4, 1, "rollback to version 3", 4);
    four.origin = Origin::ROLLBACK;
    four.rollback_of = 3;
    entries.emplace_back(four);
    return entries;
}

TEST(HistoryText, EachKindOfItemNewestFirst) {
    EXPECT_EQ(history_text(every_kind(), std::nullopt),
              "version 4  2025-12-02T00:04:00.000Z  ana (uid 1001)  rollback "
              "of version 3\n"
              "  comment: rollback to version 3\n"
              "  apply: reload, after version 1\n"
              "  result: none yet\n"
              "\n"
              "switch back at boot  2025-12-02T00:03:00.000Z  version 3 "
              "refused, back to version 1  (boot "
              "0f8fad5b-d9cb-469f-a165-70867728950e)\n"
              "  reason: too small\n"
              "\n"
              "version 3  2025-12-02T00:02:00.000Z  ana (uid 1001)  commit\n"
              "  comment: ben: \"line 2\"\n"
              "  apply: reload, after version 1\n"
              "  result: incomplete at 2025-12-02T00:02:01.250Z\n"
              "\n"
              "version 2  2025-12-02T00:01:00.000Z  ana (uid 1001)  commit\n"
              "  comment: ana: pump limits\n"
              "  apply: restart, after version 1\n"
              "  not installed: alarm, api\n"
              "  warnings: 3\n"
              "  result: failed at 2025-12-02T00:01:01.250Z, after restart, "
              "switched back to version 1\n"
              "  took: tagd 1200 ms, io no report\n"
              "\n"
              "version 1  (its commit entry has rotated out of the history)\n"
              "  result: applied at 2025-12-02T00:00:01.250Z\n");
}

// --limit counts items, a block or a switch-back line, from the newest.
TEST(HistoryText, TheLimitCountsItems) {
    EXPECT_EQ(history_text(every_kind(), 2),
              "version 4  2025-12-02T00:04:00.000Z  ana (uid 1001)  rollback "
              "of version 3\n"
              "  comment: rollback to version 3\n"
              "  apply: reload, after version 1\n"
              "  result: none yet\n"
              "\n"
              "switch back at boot  2025-12-02T00:03:00.000Z  version 3 "
              "refused, back to version 1  (boot "
              "0f8fad5b-d9cb-469f-a165-70867728950e)\n"
              "  reason: too small\n");
}

TEST(HistoryText, AnEmptyHistorySaysSo) {
    EXPECT_EQ(history_text({}, std::nullopt),
              "The history is empty: nothing was committed yet.\n");
    EXPECT_EQ(history_json({}, std::nullopt),
              "{\"command\":\"history\",\"entries\":[]}\n");
}

TEST(HistoryJson, TheSameItemsAsOneDocument) {
    EXPECT_EQ(
        history_json(every_kind(), std::nullopt),
        R"({"command":"history","entries":[)"
        R"({"kind":"version","version":4,"time":"2025-12-02T00:04:00.000Z",)"
        R"("author":{"name":"ana","uid":1001},"origin":"rollback",)"
        R"("rollback_of":3,"comment":"rollback to version 3","apply":"reload",)"
        R"("parent":1,"not_installed":[],"warnings":0,"result":null},)"
        R"({"kind":"switch_back","time":"2025-12-02T00:03:00.000Z",)"
        R"("refused":3,"target":1,)"
        R"("boot_id":"0f8fad5b-d9cb-469f-a165-70867728950e",)"
        R"("reason":"too small"},)"
        R"({"kind":"version","version":3,"time":"2025-12-02T00:02:00.000Z",)"
        R"("author":{"name":"ana","uid":1001},"origin":"commit",)"
        R"("rollback_of":null,"comment":"ben: \"line 2\"","apply":"reload",)"
        R"("parent":1,"not_installed":[],"warnings":0,)"
        R"("result":{"result":"incomplete","time":"2025-12-02T00:02:01.250Z",)"
        R"("after_restart":false,"switched_back_to":null,"processes":[]}},)"
        R"({"kind":"version","version":2,"time":"2025-12-02T00:01:00.000Z",)"
        R"("author":{"name":"ana","uid":1001},"origin":"commit",)"
        R"("rollback_of":null,"comment":"ana: pump limits","apply":"restart",)"
        R"("parent":1,"not_installed":["alarm","api"],"warnings":3,)"
        R"("result":{"result":"failed","time":"2025-12-02T00:01:01.250Z",)"
        R"("after_restart":true,"switched_back_to":1,"processes":[)"
        R"({"process":"tagd","elapsed_ms":1200},)"
        R"({"process":"io","elapsed_ms":null}]}},)"
        R"({"kind":"version","version":1,"rotated_out":true,)"
        R"("result":{"result":"applied","time":"2025-12-02T00:00:01.250Z",)"
        R"("after_restart":false,"switched_back_to":null,"processes":[]}})"
        "]}\n");
    EXPECT_EQ(history_json(every_kind(), 1).find(R"("version":3)"),
              std::string::npos);
}

TEST(HistoryText, TimesAreUtcWithMilliseconds) {
    EXPECT_EQ(utc_text(0), "1970-01-01T00:00:00.000Z");
    EXPECT_EQ(utc_text(NOW_MS + 7), "2025-12-02T00:00:00.007Z");
    EXPECT_EQ(utc_text(951'782'400'999), "2000-02-29T00:00:00.999Z");
}

// The version a rollback restores by default (D-225): the one active
// before the current one, from the history's changes of `active`.
TEST(ActiveBefore, EachCommitMovesActiveFromItsParent) {
    std::vector<HistoryEntry> entries;
    entries.emplace_back(started(1, std::nullopt, "a", 0));
    entries.emplace_back(started(2, 1, "b", 1));
    entries.emplace_back(started(3, 2, "c", 2));
    EXPECT_EQ(active_before(entries, 3), 2U);
    EXPECT_EQ(active_before(entries, 2), 1U);
    // The first version: nothing was active before it.
    EXPECT_EQ(active_before(entries, 1), std::nullopt);
    // A version no entry names (its entries rotated out).
    EXPECT_EQ(active_before(entries, 9), std::nullopt);
    EXPECT_EQ(active_before({}, 1), std::nullopt);
}

// A result `not applied` never moved `active`: the commit before it counts.
TEST(ActiveBefore, ACommitNotAppliedNeverMovedActive) {
    std::vector<HistoryEntry> entries;
    entries.emplace_back(started(1, std::nullopt, "a", 0));
    entries.emplace_back(started(2, 1, "b", 1));
    entries.emplace_back(result(2, ApplyState::NOT_APPLIED, 1));
    entries.emplace_back(started(3, 1, "c", 2));
    EXPECT_EQ(active_before(entries, 3), 1U);
    EXPECT_EQ(active_before(entries, 2), std::nullopt);
}

// A refused G2 that went back moved `active` back: rolling back from the
// version it went back to restores the refused one.
TEST(ActiveBefore, ASwitchBackMovesActiveBack) {
    std::vector<HistoryEntry> entries;
    entries.emplace_back(started(1, std::nullopt, "a", 0));
    entries.emplace_back(started(2, 1, "b", 1));
    ResultEntry failed = result(2, ApplyState::FAILED, 1);
    failed.switched_back_to = 1;
    entries.emplace_back(failed);
    EXPECT_EQ(active_before(entries, 1), 2U);
}

// The lead's case: a version reached by a switch back at boot rolls back
// to the version that ran before it, the refused one; a rollback after
// that rolls back to the version the switch back reached.
TEST(ActiveBefore, AVersionReachedAtBootRollsBackToTheRefusedOne) {
    const std::vector<HistoryEntry> entries = every_kind();
    EXPECT_EQ(active_before(std::span(entries).first(entries.size() - 1), 1),
              3U);
    EXPECT_EQ(active_before(entries, 4), 1U);
}

// The C++ review of PR 279: once rotation has left the active version's
// own `started` entry the oldest, the parent it records is the version
// active before; a switch back at boot whose target's entries rotated out
// still restores the refused version.
TEST(ActiveBefore, TheOldestEntryLeftRecordsItsParent) {
    std::vector<HistoryEntry> entries;
    entries.emplace_back(started(3, 2, "c", 2));
    entries.emplace_back(result(3, ApplyState::APPLIED, 2));
    EXPECT_EQ(active_before(entries, 3), 2U);
    entries.clear();
    entries.emplace_back(result(3, ApplyState::INCOMPLETE, 2));
    entries.emplace_back(SwitchBackEntry{.refused = 3,
                                         .target = 1,
                                         .time_ms = NOW_MS,
                                         .boot_id = "b",
                                         .reason = "too small"});
    EXPECT_EQ(active_before(entries, 1), 3U);
}

// The entries of `version` in `entries`, in their order: its result, and
// with `with_started` its `started` entry too.
std::vector<HistoryEntry> entries_of(const std::vector<HistoryEntry>& entries,
                                     confstore::VersionNumber version,
                                     bool with_started) {
    std::vector<HistoryEntry> kept;
    for (const HistoryEntry& entry : entries) {
        const auto* result = std::get_if<ResultEntry>(&entry);
        const auto* begun = std::get_if<StartedEntry>(&entry);
        if ((result != nullptr && result->version == version) ||
            (with_started && begun != nullptr && begun->version == version)) {
            kept.push_back(entry);
        }
    }
    return kept;
}

// The `config_hash` of the versions of these tests.
std::string hash_of(char digit) {
    std::string hash(confstore::DIGEST_TEXT_BYTES, digit);
    return hash;
}

std::string tag_set_text() {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_UID}};
    std::string detail;
    const Result<std::string> text =
        scada::tag::write_tag_set_json(set, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

// What `config history` prints for each version `commit_rotated` makes.
constexpr std::string_view VERSION_ONE =
    "version 1  2025-12-02T00:00:00.000Z  root (uid 0)  commit\n"
    "  comment: a version\n"
    "  apply: reload\n"
    "  result: applied at 2025-12-02T00:01:00.000Z\n";
constexpr std::string_view VERSION_TWO =
    "version 2  2025-12-02T00:00:00.000Z  root (uid 0)  commit\n"
    "  comment: a version\n"
    "  apply: reload, after version 1\n"
    "  result: applied at 2025-12-02T00:01:00.000Z\n";
constexpr std::string_view VERSION_THREE =
    "version 3  2025-12-02T00:00:00.000Z  root (uid 0)  commit\n"
    "  comment: a version\n"
    "  apply: reload, after version 2\n"
    "  result: incomplete at 2025-12-02T00:01:00.000Z\n";

class HistoryCommand : public ConfctlFixture {
protected:
    // Commits a one-file tree `text` with `hash` as its `config_hash`,
    // through `ops`, and records its result `state`.
    void commit_tree(const std::string& hash, const std::string& text,
                     ApplyState state = ApplyState::APPLIED,
                     confcommit::FileOps& ops = confcommit::system_file_ops()) {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        confcommit::CommitRequest request;
        request.tree = {{"system.yaml", text}};
        request.tag_set = tag_set_text();
        request.tag_set_names = "{}";
        request.author = {0, "root"};
        request.time_ms = NOW_MS;
        request.comment = "a version";
        request.config_id = confcommit::config_id_of(request.tree);
        request.config_hash = hash;
        request.expanded_format = "1";
        const Result<confcommit::CommitOutcome> committed = confcommit::commit(
            store.value(), lock.value(), request, context().owner, ops);
        ASSERT_TRUE(committed.ok()) << committed.status().message();
        const Result<std::string> apply =
            confstore::read_file_at(store.value().descriptor(), "apply.json",
                                    confstore::MAX_APPLY_BYTES);
        ASSERT_TRUE(apply.ok());
        Result<confstore::ApplyRecord> record =
            confstore::read_apply_record(apply.value());
        ASSERT_TRUE(record.ok());
        confstore::ApplyRecord done = std::move(record).value();
        done.state = state;
        done.finished_ms = done.started_ms + MINUTE_MS;
        ASSERT_TRUE(confcommit::record_apply_result(store.value(), lock.value(),
                                                    done, context().owner, ops)
                        .ok());
    }

    // Versions 1 to 3, the history rotated once in between.
    void commit_rotated() {
        confcommit::test_support::CrashingOps ops;
        constexpr std::size_t SMALL = 1000;
        ops.rotate_history_at(SMALL);
        commit_tree(hash_of('a'), "unit: { id: one }\n", ApplyState::APPLIED,
                    ops);
        commit_tree(hash_of('b'), "unit: { id: two }\n", ApplyState::APPLIED,
                    ops);
        commit_tree(hash_of('c'), "unit: { id: three }\n",
                    ApplyState::INCOMPLETE, ops);
    }

    // The history as rotation leaves it once only the result of `version`
    // is left: `history.1` gone, `history` that one entry. With
    // `with_started`, its `started` entry is left too, before it.
    void keep_only_result_of(confstore::VersionNumber version,
                             bool with_started = false) {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<std::vector<HistoryEntry>> entries =
            confcommit::read_history_entries(store.value());
        ASSERT_TRUE(entries.ok());
        const std::vector<HistoryEntry> kept =
            entries_of(entries.value(), version, with_started);
        ASSERT_FALSE(kept.empty());
        ASSERT_TRUE(std::holds_alternative<ResultEntry>(kept.back()));
        rewrite_history(store.value(), kept);
    }

    // Both history files replaced by `history` holding `kept`.
    void rewrite_history(const confstore::Store& store,
                         const std::vector<HistoryEntry>& kept) {
        fs::remove(this->store() / "history.1");
        fs::remove(this->store() / "history");
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store, "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        for (const HistoryEntry& entry : kept) {
            ASSERT_TRUE(confcommit::append_history(store, lock.value(), entry,
                                                   context().owner)
                            .ok());
        }
    }

    // The bytes of the history file `name`.
    [[nodiscard]] std::string history_file(const char* name) const {
        const std::ifstream file(store() / name, std::ios::binary);
        std::ostringstream bytes;
        bytes << file.rdbuf();
        return bytes.str();
    }

    // `config <command>` with `version`, `limit` and `json`: the exit code;
    // the output in `out()`, `err()`.
    // A rollback gets a comment unless `with_comment` is false.
    int run(ConfigCommand command, std::optional<std::uint64_t> version = {},
            std::optional<std::size_t> limit = {}, bool json = false,
            bool confirm = true, bool with_comment = true) {
        out_.str({});
        err_.str({});
        std::optional<std::string> comment;
        if (command == ConfigCommand::ROLLBACK && with_comment) {
            comment = "ana: back";
        }
        return run_config(ConfigRequest{.command = command,
                                        .source = {},
                                        .json = json,
                                        .confirm = confirm,
                                        .comment = std::move(comment),
                                        .version = version,
                                        .limit = limit,
                                        .old_version = {},
                                        .new_version = {},
                                        .files_only = false},
                          context(), out_, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // What a refusal must leave as it was: every name in the store and the
    // bytes of each file at its root. Not `lock`, which the first command
    // to take the store lock creates.
    [[nodiscard]] std::map<std::string, std::string> snapshot() const {
        std::map<std::string, std::string> files;
        for (const fs::directory_entry& entry :
             fs::recursive_directory_iterator(store())) {
            const std::string name =
                fs::relative(entry.path(), store()).string();
            if (name == "lock") {
                continue;
            }
            std::string text;
            if (entry.is_symlink()) {
                text = "-> " + fs::read_symlink(entry.path()).string();
            } else if (entry.is_regular_file() &&
                       entry.path().parent_path() == store()) {
                const std::ifstream file(entry.path(), std::ios::binary);
                std::ostringstream bytes;
                bytes << file.rdbuf();
                text = bytes.str();
            }
            files.emplace(name, text);
        }
        return files;
    }

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

TEST_F(HistoryCommand, AnEmptyStoreHasAnEmptyHistory) {
    EXPECT_EQ(run(ConfigCommand::HISTORY), EXIT_OK) << err();
    EXPECT_EQ(out(), "The history is empty: nothing was committed yet.\n");
    EXPECT_EQ(run(ConfigCommand::HISTORY, {}, {}, /*json=*/true), EXIT_OK)
        << err();
    EXPECT_EQ(out(), "{\"command\":\"history\",\"entries\":[]}\n");
}

// The history is read from both files, `history.1` first (13.2): a
// rotation does not hide the versions before it. One rotation: version 1
// is in `history.1` only, version 3 in `history` only.
TEST_F(HistoryCommand, BothFilesAreRead) {
    commit_rotated();
    const std::string one_started = R"("entry":"started","version":"1")";
    const std::string three_started = R"("entry":"started","version":"3")";
    ASSERT_NE(history_file("history.1").find(one_started), std::string::npos);
    ASSERT_EQ(history_file("history").find(one_started), std::string::npos);
    ASSERT_NE(history_file("history").find(three_started), std::string::npos);
    ASSERT_EQ(run(ConfigCommand::HISTORY), EXIT_OK) << err();
    EXPECT_EQ(out(), std::string(VERSION_THREE) + "\n" +
                         std::string(VERSION_TWO) + "\n" +
                         std::string(VERSION_ONE));
}

// --limit 1: the newest version only; --json, newest first too.
TEST_F(HistoryCommand, TheLimitAndJsonOfTheCommand) {
    commit_rotated();
    ASSERT_EQ(run(ConfigCommand::HISTORY, {}, 1), EXIT_OK) << err();
    EXPECT_EQ(out(), VERSION_THREE);
    ASSERT_EQ(run(ConfigCommand::HISTORY, {}, {}, /*json=*/true), EXIT_OK)
        << err();
    EXPECT_TRUE(out().starts_with(
        R"({"command":"history","entries":[{"kind":"version","version":3,)"))
        << out();
}

// History reads only: it writes nothing, not even recovery's work.
TEST_F(HistoryCommand, HistoryWritesNothing) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    std::ofstream(store() / "staging.tmp") << "left by a cut\n";
    const auto before = snapshot();
    ASSERT_EQ(run(ConfigCommand::HISTORY), EXIT_OK) << err();
    EXPECT_EQ(snapshot(), before);
}

// Each refusal of a rollback (D-225) has its own message, exit 2, and
// writes nothing.
TEST_F(HistoryCommand, NoActiveVersionIsNoRollback) {
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_REFUSED);
    EXPECT_NE(err().find("no version is active: there is nothing to roll back"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
}

TEST_F(HistoryCommand, EachRefusalWritesNothing) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    // The first version: nothing was active before it.
    auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_REFUSED);
    EXPECT_NE(err().find("no version was active before version 1 in the "
                         "history, and it has no parent: name the version to "
                         "restore"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    before = snapshot();
    // The active version.
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 3), EXIT_REFUSED);
    EXPECT_NE(err().find("version 3 is the active version: there is nothing "
                         "to roll back"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
    // A version that is not in the store.
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 9), EXIT_REFUSED);
    EXPECT_NE(err().find("version 9 is not in the store: retention removed it "
                         "with its tree, or it never existed"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
    // The same configuration as the active version, under another number.
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1), EXIT_REFUSED);
    EXPECT_NE(err().find("version 1 holds the same configuration (config_id) "
                         "as the active version 3: there is nothing to roll "
                         "back"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
    // With --json, the refusal is the document's outcome.
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1, {}, /*json=*/true), EXIT_REFUSED);
    EXPECT_NE(out().find(R"({"command":"rollback","outcome":"failed")"),
              std::string::npos)
        << out();
    EXPECT_EQ(snapshot(), before);
}

// As a commit: no way to confirm is refused before any work, and --json
// needs --confirm.
TEST_F(HistoryCommand, ARollbackNeedsAConfirmation) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, {}, {}, false, /*confirm=*/false),
              EXIT_REFUSED);
    EXPECT_NE(err().find("give --confirm"), std::string::npos) << err();
    prompter().set_interactive(true);
    EXPECT_EQ(
        run(ConfigCommand::ROLLBACK, {}, {}, /*json=*/true, /*confirm=*/false),
        EXIT_REFUSED);
    EXPECT_NE(err().find("--json needs --confirm"), std::string::npos) << err();
    EXPECT_EQ(snapshot(), before);
    EXPECT_TRUE(prompter().questions().empty());
}

// The lead's correction (D-225): only the same whole configuration, the
// same `config_id`, is refused. A change that only a reload applies keeps
// `config_hash` and is rolled back: here it goes on to the copy and the
// validation child, which this fixture does not have.
TEST_F(HistoryCommand, TheSameTagSetIsNotTheSameConfiguration) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('a'), "unit: { id: one, name: B }\n");
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1), EXIT_FAILED) << err();
    EXPECT_EQ(err().find("nothing to roll back"), std::string::npos) << err();
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The comment is taken as a commit takes it: with no terminal and no
// --comment, refused before any work; --json needs --comment too.
TEST_F(HistoryCommand, ARollbackNeedsAComment) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, {}, {}, false, true,
                  /*with_comment=*/false),
              EXIT_REFUSED);
    EXPECT_NE(err().find("a rollback needs a comment: give --comment"),
              std::string::npos)
        << err();
    prompter().set_interactive(true);
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, {}, {}, /*json=*/true, true,
                  /*with_comment=*/false),
              EXIT_REFUSED);
    EXPECT_NE(err().find("a rollback needs a comment: give --comment"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
    EXPECT_TRUE(prompter().questions().empty());
}

// The systems review of PR 279: a version that is there but cannot be
// opened (here a damaged `meta.json`) is a failure of the store, told with
// its own message and exit 1, not "not in the store"; nothing is written.
TEST_F(HistoryCommand, AVersionThatCannotBeOpenedIsAFailure) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    const fs::path meta = store() / "versions" / "1" / "meta.json";
    fs::permissions(meta, fs::perms::owner_write, fs::perm_options::add);
    std::ofstream(meta, std::ios::trunc) << "{\"format\":";
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1), EXIT_FAILED) << err();
    EXPECT_EQ(err().find("not in the store"), std::string::npos) << err();
    EXPECT_NE(err().find("scadactl: "), std::string::npos) << err();
    EXPECT_EQ(snapshot(), before);
}

// The C++ review of PR 279: once rotation has dropped every entry that made
// version 3 active (only its result is left), the default target is its
// parent as its commit recorded it, and the command says so. The rollback
// then goes on to the copy and the validation child, which this fixture
// does not have.
TEST_F(HistoryCommand, ARotatedOutChangeRestoresTheParent) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    commit_tree(hash_of('c'), "unit: { id: three }\n");
    keep_only_result_of(3);
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_FAILED) << err();
    EXPECT_NE(err().find("scadactl: the history no longer shows how version "
                         "3 became active: restoring its parent, version 2\n"),
              std::string::npos)
        << err();
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The C++ review of PR 279: rotation has left the active version's own
// `started` entry the oldest. The history still records its parent, which
// the rollback restores without a note: version 2's tree, which alone holds
// a link, so stage 1 refuses the copy and nothing is committed.
TEST_F(HistoryCommand, TheOldestStartedEntryLeftNamesTheParent) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    commit_tree(hash_of('c'), "unit: { id: three }\n");
    keep_only_result_of(3, /*with_started=*/true);
    const fs::path tree = store() / "versions" / "2" / "tree";
    fs::permissions(tree, fs::perms::owner_write, fs::perm_options::add);
    fs::create_symlink("system.yaml", tree / "link.yaml");
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_FAILED) << err();
    EXPECT_NE(err().find("is refused by the rules of stage 1: nothing was "
                         "committed"),
              std::string::npos)
        << err();
    EXPECT_EQ(err().find("the history no longer shows"), std::string::npos)
        << err();
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

// The first version has no parent: with its entries rotated out too, the
// rollback is refused and a version asked for.
TEST_F(HistoryCommand, AVersionWithNoParentAndNoChangeIsRefused) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    keep_only_result_of(1);
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_REFUSED);
    EXPECT_NE(err().find("no version was active before version 1 in the "
                         "history, and it has no parent: name the version to "
                         "restore"),
              std::string::npos)
        << err();
    EXPECT_EQ(snapshot(), before);
}

// The C++ review of PR 279: a copy into `rechecked.tmp/` that fails part
// way leaves nothing behind; one stage 1 refuses writes nothing.
TEST_F(HistoryCommand, AFailedCopyLeavesNoRecheckedTree) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    confcommit::test_support::CrashingOps ops;
    ops.fail_once("create system.yaml");
    context().ops = &ops;
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1), EXIT_FAILED) << err();
    EXPECT_TRUE(
        std::ranges::find(ops.calls(), "make_directory rechecked.tmp") !=
        ops.calls().end());
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
    context().ops = &confcommit::system_file_ops();
    // A link in the stored tree: stage 1 refuses the copy.
    const fs::path tree = store() / "versions" / "1" / "tree";
    fs::permissions(tree, fs::perms::owner_write, fs::perm_options::add);
    fs::create_symlink("system.yaml", tree / "link.yaml");
    EXPECT_EQ(run(ConfigCommand::ROLLBACK, 1), EXIT_FAILED) << err();
    EXPECT_NE(err().find("is refused by the rules of stage 1: nothing was "
                         "committed"),
              std::string::npos)
        << err();
    EXPECT_FALSE(fs::exists(store() / "rechecked.tmp"));
}

TEST_F(HistoryCommand, NotRootIsRefusedFirst) {
    commit_tree(hash_of('a'), "unit: { id: one }\n");
    commit_tree(hash_of('b'), "unit: { id: two }\n");
    context().credentials.real_uid = 1;
    const auto before = snapshot();
    EXPECT_EQ(run(ConfigCommand::ROLLBACK), EXIT_REFUSED);
    EXPECT_EQ(snapshot(), before);
}

}  // namespace
}  // namespace scada::confctl
