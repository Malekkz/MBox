// `scadactl config diff` (decision D-299) against a real store under its
// lock: the text and JSON forms, the not-text and line-end reports, each
// bound at its limit and one past it, the refusals, which read no tree,
// a busy lock, a damaged tree, and that the output comes after the lock
// is released and the store is left as it was.

#include "diff.h"
#include "confctl_fixture.h"

#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/conf/config_id.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <map>
#include <new>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {
namespace {

namespace fs = std::filesystem;
using test_support::ConfctlFixture;
using test_support::NOW_MS;

using Files = std::map<std::string, std::string>;

constexpr std::uint32_t TAGD_UID = 900;
constexpr std::size_t MIB = std::size_t{1024} * 1024;

std::string tag_set_text() {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_UID}};
    std::string detail;
    const Result<std::string> text =
        scada::tag::write_tag_set_json(set, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

std::vector<confcommit::TreeFile> tree_files(const Files& files) {
    std::vector<confcommit::TreeFile> tree;
    for (const auto& [path, bytes] : files) {
        tree.push_back({path, bytes});
    }
    return tree;
}

// The `config_id` of `files` as the header shows it.
std::string id_of(const Files& files) {
    return confcommit::config_id_of(tree_files(files));
}

std::string sha_of(std::string_view bytes) {
    std::vector<std::uint8_t> data;
    data.reserve(bytes.size());
    for (const char character : bytes) {
        data.push_back(static_cast<std::uint8_t>(character));
    }
    return conf::hex_text(scada::sha256(data));
}

// `count` lines whose bytes, as `+` lines of a hunk with their line feeds,
// come to `body` exactly: each line costs its mark, its bytes and its
// line feed.
std::string lines_of_body(std::size_t count, std::size_t body) {
    constexpr std::size_t WIDTH = 100;
    std::string text;
    for (std::size_t line = 0; line + 1 < count; ++line) {
        text += std::string(WIDTH - 1, 'x') + "\n";
    }
    const std::size_t last = body - (count - 1) * (WIDTH + 1) - 1;
    text += std::string(last - 1, 'y') + "\n";
    return text;
}

// `config diff 1 2`.
ConfigRequest diff_request(bool json) {
    return ConfigRequest{.command = ConfigCommand::DIFF,
                         .source = {},
                         .json = json,
                         .confirm = false,
                         .comment = {},
                         .version = {},
                         .limit = {},
                         .old_version = 1,
                         .new_version = 2,
                         .files_only = false};
}

class DiffCommand : public ConfctlFixture {
protected:
    // Commits `files` as the next version and records it applied.
    void commit(const Files& files) {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        confcommit::CommitRequest request;
        request.tree = tree_files(files);
        request.tag_set = tag_set_text();
        request.tag_set_names = "{}";
        request.author = {0, "root"};
        request.time_ms = NOW_MS;
        request.comment = "a version";
        request.config_id = confcommit::config_id_of(request.tree);
        request.config_hash = std::string(confstore::DIGEST_TEXT_BYTES, 'a');
        request.expanded_format = "1";
        confcommit::FileOps& ops = confcommit::system_file_ops();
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
        done.state = confstore::ApplyState::APPLIED;
        done.finished_ms = done.started_ms + 1;
        ASSERT_TRUE(confcommit::record_apply_result(store.value(), lock.value(),
                                                    done, context().owner, ops)
                        .ok());
    }

    // Writes `files` as staging/, replacing what was staged.
    void stage(const Files& files) {
        fs::remove_all(staging());
        fs::create_directory(staging());
        for (const auto& [path, bytes] : files) {
            const fs::path full = staging() / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << bytes;
        }
    }

    int run(bool json = false, std::optional<std::uint64_t> old_version = {},
            std::optional<std::uint64_t> new_version = {},
            bool files_only = false) {
        out_.str({});
        err_.str({});
        return run_on(out_, json, old_version, new_version, files_only);
    }

    int run_on(std::ostream& out, bool json,
               std::optional<std::uint64_t> old_version,
               std::optional<std::uint64_t> new_version, bool files_only) {
        return run_config(ConfigRequest{.command = ConfigCommand::DIFF,
                                        .source = {},
                                        .json = json,
                                        .confirm = false,
                                        .comment = {},
                                        .version = {},
                                        .limit = {},
                                        .old_version = old_version,
                                        .new_version = new_version,
                                        .files_only = files_only},
                          context(), out, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // Every name in the store and the bytes of each regular file, but the
    // lock, which the first command creates.
    [[nodiscard]] Files snapshot() const {
        Files files;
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
            } else if (entry.is_regular_file()) {
                const std::ifstream file(entry.path(), std::ios::binary);
                std::ostringstream bytes;
                bytes << file.rdbuf();
                text = bytes.str();
            }
            files.emplace(name, text);
        }
        return files;
    }

    // The directory of version `number`'s tree, made writable for a test
    // that damages it.
    fs::path writable_tree(confstore::VersionNumber number) {
        const fs::path version = store() / "versions" / std::to_string(number);
        const fs::path tree = version / "tree";
        fs::permissions(version, fs::perms::owner_all, fs::perm_options::add);
        fs::permissions(tree, fs::perms::owner_all, fs::perm_options::add);
        return tree;
    }

private:
    std::ostringstream out_;
    std::ostringstream err_;
};

Files old_tree() {
    return {
        {"system.yaml", "unit: { id: site-0042, name: A }\n"},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"alarms/old.yaml", "alarms: []\n"},
        {"templates/meter_a.yaml",
         "template: meter_a\nfields:\n  a: 1\n  b: 2\n  c: 3\n  d: 4\n  e: 5\n"
         "  f: 6\n  g: 7\n"},
    };
}

Files new_tree() {
    Files files = old_tree();
    files.erase("alarms/old.yaml");
    files["tags/pumps.yaml"] = "tags:\n  - p1\n";
    files["templates/meter_a.yaml"] =
        "template: meter_a\nfields:\n  a: 1\n  b: 2\n  c: 3\n  d: 40\n  e: 5\n"
        "  f: 6\n  g: 7\n";
    return files;
}

// The default form: staging/ against the active version, in text.
TEST_F(DiffCommand, StagingAgainstTheActiveVersionAsText) {
    commit(old_tree());
    stage(new_tree());
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_EQ(err(), "");
    EXPECT_EQ(out(), "old: version 1 (active), config_id " + id_of(old_tree()) +
                         ", 4 files\n"
                         "new: staging, config_id " +
                         id_of(new_tree()) +
                         ", 4 files\n"
                         "removed   alarms/old.yaml\n"
                         "added     tags/pumps.yaml\n"
                         "changed   templates/meter_a.yaml\n"
                         "3 files differ: 1 changed, 1 added, 1 removed\n"
                         "--- version 1/alarms/old.yaml\n"
                         "+++ /dev/null\n"
                         "@@ -1,1 +0,0 @@\n"
                         "-alarms: []\n"
                         "--- /dev/null\n"
                         "+++ staging/tags/pumps.yaml\n"
                         "@@ -0,0 +1,2 @@\n"
                         "+tags:\n"
                         "+  - p1\n"
                         "--- version 1/templates/meter_a.yaml\n"
                         "+++ staging/templates/meter_a.yaml\n"
                         "@@ -3,7 +3,7 @@\n"
                         "   a: 1\n"
                         "   b: 2\n"
                         "   c: 3\n"
                         "-  d: 4\n"
                         "+  d: 40\n"
                         "   e: 5\n"
                         "   f: 6\n"
                         "   g: 7\n");
}

TEST_F(DiffCommand, StagingAgainstTheActiveVersionAsJson) {
    commit(old_tree());
    stage(new_tree());
    ASSERT_EQ(run(/*json=*/true), EXIT_OK) << err();
    const std::string old_meter = old_tree().at("templates/meter_a.yaml");
    const std::string new_meter = new_tree().at("templates/meter_a.yaml");
    const std::string pumps = new_tree().at("tags/pumps.yaml");
    EXPECT_EQ(
        out(),
        R"({"command":"diff","outcome":"compared","identical":false,)"
        R"("old":{"source":"version","version":1,"active":true,"config_id":")" +
            id_of(old_tree()) +
            R"(","files":4},"new":{"source":"staging","config_id":")" +
            id_of(new_tree()) +
            R"(","files":4},"counts":{"changed":1,"added":1,"removed":1},)"
            R"("files":[{"path":"alarms/old.yaml","change":"removed",)"
            R"("old_bytes":11,"old_sha256":")" +
            sha_of("alarms: []\n") +
            R"(","content":"text","hunks":[{"old_start":1,"old_lines":1,)"
            R"("new_start":0,"new_lines":0,"lines":["-alarms: []"]}]},)"
            R"({"path":"tags/pumps.yaml","change":"added","new_bytes":)" +
            std::to_string(pumps.size()) + R"(,"new_sha256":")" +
            sha_of(pumps) +
            R"(","content":"text","hunks":[{"old_start":0,"old_lines":0,)"
            R"("new_start":1,"new_lines":2,"lines":["+tags:","+  - p1"]}]},)"
            R"({"path":"templates/meter_a.yaml","change":"changed","old_bytes":)" +
            std::to_string(old_meter.size()) + R"(,"old_sha256":")" +
            sha_of(old_meter) + R"(","new_bytes":)" +
            std::to_string(new_meter.size()) + R"(,"new_sha256":")" +
            sha_of(new_meter) +
            R"(","content":"text","hunks":[{"old_start":3,"old_lines":7,)"
            R"("new_start":3,"new_lines":7,"lines":["   a: 1","   b: 2",)"
            R"("   c: 3","-  d: 4","+  d: 40","   e: 5","   f: 6","   g: 7"]}]}]})"
            "\n");
}

TEST_F(DiffCommand, IdenticalTreesHaveNoDifferences) {
    commit(old_tree());
    stage(old_tree());
    ASSERT_EQ(run(), EXIT_OK) << err();
    const std::string config_id = id_of(old_tree());
    EXPECT_EQ(out(), "old: version 1 (active), config_id " + config_id +
                         ", 4 files\nnew: staging, config_id " + config_id +
                         ", 4 files\nno differences\n");
    ASSERT_EQ(run(/*json=*/true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("identical":true,)"), std::string::npos) << out();
    EXPECT_NE(out().find(R"("counts":{"changed":0,"added":0,"removed":0},)"
                         R"("files":[]})"),
              std::string::npos)
        << out();
}

// Two stored versions, either way round, and one version against itself.
TEST_F(DiffCommand, TwoStoredVersions) {
    const Files first = {{"system.yaml", "unit: { id: one }\n"}};
    const Files second = {{"system.yaml", "unit: { id: two }\n"}};
    commit(first);
    commit(second);
    ASSERT_EQ(run(false, 1, 2), EXIT_OK) << err();
    EXPECT_EQ(out(), "old: version 1, config_id " + id_of(first) +
                         ", 1 file\nnew: version 2 (active), config_id " +
                         id_of(second) +
                         ", 1 file\nchanged   system.yaml\n"
                         "1 file differs: 1 changed, 0 added, 0 removed\n"
                         "--- version 1/system.yaml\n"
                         "+++ version 2/system.yaml\n"
                         "@@ -1,1 +1,1 @@\n"
                         "-unit: { id: one }\n"
                         "+unit: { id: two }\n");
    ASSERT_EQ(run(true, 2, 1), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("old":{"source":"version","version":2,)"
                         R"("active":true,)"),
              std::string::npos)
        << out();
    EXPECT_NE(out().find(R"("new":{"source":"version","version":1,)"
                         R"("active":false,)"),
              std::string::npos)
        << out();
    ASSERT_EQ(run(false, 1, 1), EXIT_OK) << err();
    EXPECT_EQ(out(), "old: version 1, config_id " + id_of(first) +
                         ", 1 file\nnew: version 1, config_id " + id_of(first) +
                         ", 1 file\nno differences\n");
}

// Before the first commit every staged file is added.
TEST_F(DiffCommand, NoActiveVersion) {
    const Files staged = {{"system.yaml", "unit: { id: one }\n"}};
    stage(staged);
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_EQ(out(), "old: no active version\nnew: staging, config_id " +
                         id_of(staged) +
                         ", 1 file\nadded     system.yaml\n"
                         "1 file differs: 0 changed, 1 added, 0 removed\n"
                         "--- /dev/null\n"
                         "+++ staging/system.yaml\n"
                         "@@ -0,0 +1,1 @@\n"
                         "+unit: { id: one }\n");
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("identical":false,"old":{"source":"none"},)"),
              std::string::npos)
        << out();
}

Files not_text_old() {
    return {{"system.yaml", "unit: { id: one }\n"},
            {"tags/a.yaml", "a\n"},
            {"tags/b.yaml", "b\n"},
            {"tags/c.yaml", "c\n"}};
}

// A NUL, an ESC sequence and invalid UTF-8.
Files not_text_new() {
    Files staged = not_text_old();
    staged["tags/a.yaml"] = std::string("a\0\n", 3);
    staged["tags/b.yaml"] = "b\x1b[2J\n";
    staged["tags/c.yaml"] = "c\xc3\x28\n";
    return staged;
}

// A staged file that is not text is shown by its sizes and hashes.
TEST_F(DiffCommand, AFileThatIsNotTextIsShownByItsHashes) {
    commit(not_text_old());
    Files staged = not_text_new();
    stage(staged);
    ASSERT_EQ(run(), EXIT_OK) << err();
    const std::string text = out();
    EXPECT_NE(text.find("--- version 1/tags/a.yaml\n+++ staging/tags/a.yaml\n"
                        "not text: 2 to 3 bytes, sha256 " +
                        sha_of("a\n") + " to " + sha_of(staged["tags/a.yaml"]) +
                        "\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("+++ staging/tags/b.yaml\nnot text: 2 to 6 bytes"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("+++ staging/tags/c.yaml\nnot text: 2 to 4 bytes"),
              std::string::npos)
        << text;
}

// Nothing but printable ASCII and line feeds reaches the terminal.
TEST_F(DiffCommand, NoControlByteReachesTheTerminal) {
    commit(not_text_old());
    stage(not_text_new());
    ASSERT_EQ(run(), EXIT_OK) << err();
    constexpr unsigned char FIRST_PRINTABLE = 0x20;
    constexpr unsigned char DELETE = 0x7F;
    EXPECT_TRUE(std::ranges::all_of(out(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte == '\n' || (byte >= FIRST_PRINTABLE && byte < DELETE);
    })) << out();
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("content":"not_text"})"), std::string::npos)
        << out();
}

// A carriage return in a line is shown as ^M; a change of line ends alone
// is reported as such, not as every line changed.
TEST_F(DiffCommand, CarriageReturnsAndLineEnds) {
    const Files old_files = {{"system.yaml", "unit: { id: one }\n"},
                             {"tags/a.yaml", "a\nb\n"},
                             {"tags/b.yaml", "x\ny\nz"}};
    commit(old_files);
    Files staged = old_files;
    staged["tags/a.yaml"] = "a\r\nb\r\n";
    staged["tags/b.yaml"] = "x\ny\rq\nz";
    stage(staged);
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_NE(out().find("+++ staging/tags/a.yaml\n"
                         "line ends only (CRLF/LF): 4 to 6 bytes, sha256 "),
              std::string::npos)
        << out();
    EXPECT_NE(out().find("@@ -1,3 +1,3 @@\n x\n-y\n+y^Mq\n z\n"
                         "\\ No newline at end of file\n"),
              std::string::npos)
        << out();
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("content":"line_ends_only"})"), std::string::npos)
        << out();
    EXPECT_NE(out().find(R"("+y\u000dq")"), std::string::npos) << out();
}

// A right-to-left override and a zero-width space in a staged file are
// escaped in the text output as diagnostics escape them (D-110), and
// written as `\u` escapes in JSON: no viewer renders them (D-299).
TEST_F(DiffCommand, InvisibleAndReorderingCharactersAreEscaped) {
    const Files old_files = {{"system.yaml", "unit: { id: one }\n"},
                             {"tags/a.yaml", "id: x\nname: ab\n"}};
    commit(old_files);
    Files staged = old_files;
    staged["tags/a.yaml"] =
        "id: \xE2\x80\xAE"
        "evil\nname: a\xE2\x80\x8B"
        "b\n";
    stage(staged);
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_TRUE(
        out().ends_with("@@ -1,2 +1,2 @@\n"
                        "-id: x\n"
                        "-name: ab\n"
                        "+id: \\u202Eevil\n"
                        "+name: a\\u200Bb\n"
                        "note: invisible or reordering characters are shown "
                        "escaped, as \\uNNNN\n"))
        << out();
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("lines":["-id: x","-name: ab",)"
                         R"("+id: \u202eevil","+name: a\u200bb"]}]})"),
              std::string::npos)
        << out();
    EXPECT_EQ(out().find("\xE2\x80"), std::string::npos) << out();
}

// --files: the names and counts only.
TEST_F(DiffCommand, FilesOnly) {
    commit(old_tree());
    stage(new_tree());
    ASSERT_EQ(run(false, {}, {}, /*files_only=*/true), EXIT_OK) << err();
    EXPECT_TRUE(
        out().ends_with("changed   templates/meter_a.yaml\n"
                        "3 files differ: 1 changed, 1 added, 1 removed\n"))
        << out();
    ASSERT_EQ(run(true, {}, {}, true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("content":"text","hunks_omitted":"files_only"})"),
              std::string::npos)
        << out();
    EXPECT_EQ(out().find(R"("hunks":)"), std::string::npos) << out();
}

// Paths in byte order, the order of config_id: '.' before '_' before a
// letter.
TEST_F(DiffCommand, PathsInByteOrder) {
    stage({{"system.yaml", "s\n"},
           {"templates/ab.yaml", "1\n"},
           {"templates/a_b.yaml", "2\n"},
           {"templates/a.yaml", "3\n"}});
    ASSERT_EQ(run(false, {}, {}, true), EXIT_OK) << err();
    EXPECT_NE(out().find("added     system.yaml\n"
                         "added     templates/a.yaml\n"
                         "added     templates/a_b.yaml\n"
                         "added     templates/ab.yaml\n"),
              std::string::npos)
        << out();
}

// 1 MiB of lines of 1 KiB, the first changed if `changed`.
std::string mebibyte(bool changed) {
    constexpr std::size_t LINE = 1024;
    std::string text;
    for (std::size_t line = 0; line < MIB / LINE; ++line) {
        text += std::string(LINE - 1, 'a') + "\n";
    }
    if (changed) {
        text[0] = 'b';
    }
    return text;
}

// Lines for files of at most 1 MiB on both sides.
TEST_F(DiffCommand, AFileOfOneMebibyteIsShownWithLines) {
    ASSERT_EQ(mebibyte(false).size(), MIB);
    commit({{"system.yaml", "s\n"}, {"tags/a.yaml", mebibyte(false)}});
    stage({{"system.yaml", "s\n"}, {"tags/a.yaml", mebibyte(true)}});
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("hunks":[{"old_start":1,"old_lines":4,)"),
              std::string::npos);
}

TEST_F(DiffCommand, AFileOneByteOverOneMebibyteIsTooLarge) {
    commit({{"system.yaml", "s\n"}, {"tags/a.yaml", mebibyte(false)}});
    stage({{"system.yaml", "s\n"}, {"tags/a.yaml", mebibyte(true) + "c"}});
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("hunks_omitted":"too_large"})"), std::string::npos);
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_NE(out().find("too large to show (over 1 MiB): 1048576 to 1048577 "
                         "bytes, sha256 "),
              std::string::npos);
}

// At most 2,000 removed and added lines per file.
TEST_F(DiffCommand, TheBoundOfChangedLines) {
    std::string old_text;
    std::string new_text;
    constexpr int HALF_OF_THE_BOUND = 1000;
    for (int line = 0; line < HALF_OF_THE_BOUND; ++line) {
        old_text += "a" + std::to_string(line) + "\n";
        new_text += "b" + std::to_string(line) + "\n";
    }
    commit({{"system.yaml", "s\n"}, {"tags/a.yaml", old_text}});
    stage({{"system.yaml", "s\n"}, {"tags/a.yaml", new_text}});
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("hunks":[{"old_start":1,"old_lines":1000,)"),
              std::string::npos);
    stage({{"system.yaml", "s\n"}, {"tags/a.yaml", new_text + "b\n"}});
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_NE(out().find(R"("hunks_omitted":"too_many_differences"})"),
              std::string::npos);
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_NE(out().find("too many differences to show (over 2000 changed "
                         "lines): 4890 to 4892 bytes"),
              std::string::npos);
}

// The bytes of an added file's section in the text output: its `---` and
// `+++` lines, its `@@` line and `body` bytes of `+` lines.
std::size_t added_section(const std::string& path, std::size_t lines,
                          std::size_t body) {
    return std::string("--- /dev/null\n").size() +
           ("+++ staging/" + path + "\n").size() +
           ("@@ -0,0 +1," + std::to_string(lines) + " @@\n").size() + body;
}

// Four added files of 2,000 lines, then a fifth that brings the difference
// text to 4 MiB and `over` bytes. `system.yaml` is empty: no hunk.
Files filled_to_the_limit(std::size_t over) {
    constexpr std::size_t LINES = 2000;
    constexpr std::size_t BODY = 1'000'000;
    constexpr std::size_t LAST_LINES = 1000;
    Files files = {{"system.yaml", ""}};
    std::size_t total =
        std::string("--- /dev/null\n+++ staging/system.yaml\n").size();
    for (const char* path : {"templates/t1.yaml", "templates/t2.yaml",
                             "templates/t3.yaml", "templates/t4.yaml"}) {
        files[path] = lines_of_body(LINES, BODY);
        total += added_section(path, LINES, BODY);
    }
    const std::string last = "templates/t5.yaml";
    files[last] =
        lines_of_body(LAST_LINES, (4 * MIB) + over - total -
                                      added_section(last, LAST_LINES, 0));
    return files;
}

// At most 4 MiB of difference text in all: each file's `---` and `+++`
// lines and hunks.
TEST_F(DiffCommand, DifferenceTextOfFourMebibytesIsShown) {
    stage(filled_to_the_limit(0));
    ASSERT_EQ(run(true), EXIT_OK) << err();
    EXPECT_EQ(out().find("output_limit"), std::string::npos);
    EXPECT_NE(out().find(R"("path":"templates/t5.yaml","change":"added",)"),
              std::string::npos);
}

TEST_F(DiffCommand, OneByteMoreAndTheLastFileIsListedWithoutLines) {
    stage(filled_to_the_limit(1));
    ASSERT_EQ(run(true), EXIT_OK) << err();
    const std::size_t fifth = out().find(R"("path":"templates/t5.yaml")");
    ASSERT_NE(fifth, std::string::npos);
    EXPECT_NE(out().find(R"("hunks_omitted":"output_limit"})", fifth),
              std::string::npos);
    EXPECT_EQ(out().find("output_limit"), out().rfind("output_limit"));
    ASSERT_EQ(run(), EXIT_OK) << err();
    EXPECT_TRUE(out().ends_with(
        "+++ staging/templates/t5.yaml\n"
        "lines not shown: the differences shown reached 4 MiB\n"));
}

// Each refusal exits 2, reads no tree and leaves the store as it was.
TEST_F(DiffCommand, RefusalsReadNothing) {
    commit(old_tree());
    const Files before = snapshot();
    ASSERT_EQ(run(false, 1, 7), EXIT_REFUSED);
    EXPECT_EQ(err(), "scadactl: version 7 is not in the store\n");
    EXPECT_EQ(out(), "");
    ASSERT_EQ(run(true, 9, 1), EXIT_REFUSED);
    EXPECT_EQ(out(), R"({"command":"diff","outcome":"failed",)"
                     R"("error":"version 9 is not in the store"})"
                     "\n");
    ASSERT_EQ(run(), EXIT_REFUSED);
    EXPECT_EQ(err(),
              "scadactl: nothing is staged: run scadactl config stage first\n");
    EXPECT_EQ(snapshot(), before);
}

// A comparison writes nothing in the store.
TEST_F(DiffCommand, TheStoreIsLeftAsItWas) {
    commit(old_tree());
    commit(new_tree());
    stage(old_tree());
    const Files before = snapshot();
    ASSERT_EQ(run(), EXIT_OK) << err();
    ASSERT_EQ(run(true, 1, 2), EXIT_OK) << err();
    EXPECT_EQ(snapshot(), before);
}

// Another process that holds the store lock: a child of `fork` takes it,
// says so through a pipe, and keeps it until it is released.
class LockHolder {
public:
    explicit LockHolder(const fs::path& root) {
        std::array<int, 2> held{};
        std::array<int, 2> release{};
        if (::pipe(held.data()) != 0 || ::pipe(release.data()) != 0) {
            return;
        }
        pid_ = ::fork();
        if (pid_ == 0) {
            static_cast<void>(::close(held[0]));
            static_cast<void>(::close(release[1]));
            hold(root, held[1], release[0]);
        }
        static_cast<void>(::close(held[1]));
        static_cast<void>(::close(release[0]));
        held_ = held[0];
        release_ = release[1];
        char byte = 0;
        holding_ = pid_ > 0 && ::read(held_, &byte, 1) == 1 && byte == 'y';
    }
    ~LockHolder() { static_cast<void>(release()); }
    LockHolder(const LockHolder&) = delete;
    LockHolder& operator=(const LockHolder&) = delete;
    LockHolder(LockHolder&&) = delete;
    LockHolder& operator=(LockHolder&&) = delete;

    [[nodiscard]] bool holding() const noexcept { return holding_; }
    [[nodiscard]] pid_t pid() const noexcept { return pid_; }

    // Lets the child release the lock and end; its wait status, or -1.
    int release() {
        if (pid_ <= 0) {
            return -1;
        }
        const char byte = 'r';
        const bool told = ::write(release_, &byte, 1) == 1;
        int status = -1;
        const bool waited = told && ::waitpid(pid_, &status, 0) == pid_;
        static_cast<void>(::close(held_));
        static_cast<void>(::close(release_));
        pid_ = -1;
        return waited ? status : -1;
    }

private:
    [[noreturn]] static void hold(const fs::path& root, int held, int release) {
        const Result<confstore::Store> store = confstore::Store::open(root);
        if (!store.ok()) {
            ::_exit(1);
        }
        // Held until this child ends.
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "scadactl config commit",
            std::chrono::milliseconds(0));
        char byte = lock.ok() ? 'y' : 'n';
        if (::write(held, &byte, 1) != 1 || ::read(release, &byte, 1) != 1) {
            ::_exit(2);
        }
        ::_exit(lock.ok() ? 0 : 1);
    }

    pid_t pid_ = -1;
    int held_ = -1;
    int release_ = -1;
    bool holding_ = false;
};

// Another process holds the store lock: diff fails, naming it.
TEST_F(DiffCommand, ABusyStoreNamesItsHolder) {
    stage(old_tree());
    LockHolder holder(store());
    ASSERT_TRUE(holder.holding());
    EXPECT_EQ(run(), EXIT_FAILED);
    EXPECT_NE(err().find("scadactl: the configuration store is in use by "
                         "scadactl config commit (pid " +
                         std::to_string(holder.pid()) + ")\n"),
              std::string::npos)
        << err();
    EXPECT_EQ(out(), "");
    EXPECT_EQ(holder.release(), 0);
    EXPECT_EQ(run(), EXIT_OK) << err();
}

// Memory that runs out while a stored tree is opened under the lock: the
// store reports it as a failure of its own (exit 1), and the lock is
// released.
TEST_F(DiffCommand, MemoryThatRunsOutInTheStoreIsAFailure) {
    commit(old_tree());
    commit(new_tree());
    Result<confstore::Store> store = confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    store.value().set_step_hook_for_test(
        [](confstore::Store::ReadStep /*where*/,
           confstore::VersionNumber /*number*/) { throw std::bad_alloc(); });
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(detail::run_diff(diff_request(true), context(), store.value(),
                               out, err),
              EXIT_FAILED);
    EXPECT_EQ(err.str(), "scadactl: no memory to read the version store\n");
    EXPECT_EQ(out.str(), R"({"command":"diff","outcome":"failed",)"
                         R"("error":"no memory to read the version store"})"
                         "\n");
    EXPECT_TRUE(confstore::StoreLock::acquire(store.value(), "test",
                                              std::chrono::milliseconds(0))
                    .ok());
}

// Output whose first write runs out of memory.
class OutOfMemory final : public std::stringbuf {
protected:
    std::streamsize xsputn(const char* /*text*/,
                           std::streamsize /*count*/) override {
        throw std::bad_alloc();
    }
    int_type overflow(int_type /*character*/) override {
        throw std::bad_alloc();
    }
};

// std::bad_alloc that leaves the comparison or its output is caught in
// run_diff: "out of memory", exit 1, once the lock is released. An
// allocation inside the comparison itself cannot be made to fail without a
// hook in the library; the output's is the same catch.
TEST_F(DiffCommand, OutOfMemoryIsAFailure) {
    commit(old_tree());
    commit(new_tree());
    Result<confstore::Store> store = confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    OutOfMemory buffer;
    std::ostream out(&buffer);
    out.exceptions(std::ios::badbit);
    std::ostringstream err;
    EXPECT_EQ(detail::run_diff(diff_request(false), context(), store.value(),
                               out, err),
              EXIT_FAILED);
    EXPECT_EQ(err.str(), "scadactl: out of memory\n");
    EXPECT_TRUE(confstore::StoreLock::acquire(store.value(), "test",
                                              std::chrono::milliseconds(0))
                    .ok());
}

// A stored tree that stage 1 now refuses is damage: exit 1.
TEST_F(DiffCommand, ADamagedStoredTreeFails) {
    commit(old_tree());
    commit(new_tree());
    const fs::path tree = writable_tree(1);
    fs::remove(tree / "areas.yaml");
    fs::create_symlink("/etc/passwd", tree / "areas.yaml");
    ASSERT_EQ(run(false, 1, 2), EXIT_FAILED);
    EXPECT_TRUE(
        err().starts_with("scadactl: version 1's tree cannot be "
                          "compared: "))
        << err();
    fs::remove(tree / "areas.yaml");
    fs::remove_all(tree);
    ASSERT_EQ(run(true, 2, 1), EXIT_FAILED);
    EXPECT_EQ(out(), R"({"command":"diff","outcome":"failed",)"
                     R"("error":"version 1's tree/ cannot be opened"})"
                     "\n");
}

// The output is written only once the lock is released: a writer that
// waits for the terminal never holds the store.
class LockProbe final : public std::stringbuf {
public:
    explicit LockProbe(fs::path store) : store_(std::move(store)) {}
    [[nodiscard]] std::optional<bool> free_at_first_write() const {
        return free_;
    }

protected:
    std::streamsize xsputn(const char* text, std::streamsize count) override {
        probe();
        return std::stringbuf::xsputn(text, count);
    }
    int_type overflow(int_type character) override {
        probe();
        return std::stringbuf::overflow(character);
    }

private:
    void probe() {
        if (free_.has_value()) {
            return;
        }
        const Result<confstore::Store> store =
            confstore::Store::open(store_.string());
        free_ = store.ok() &&
                confstore::StoreLock::acquire(store.value(), "probe",
                                              std::chrono::milliseconds(0))
                    .ok();
    }

    fs::path store_;
    std::optional<bool> free_;
};

TEST_F(DiffCommand, TheOutputComesAfterTheLockIsReleased) {
    commit(old_tree());
    stage(new_tree());
    LockProbe probe(store());
    std::ostream out(&probe);
    ASSERT_EQ(run_on(out, false, {}, {}, false), EXIT_OK) << err();
    EXPECT_EQ(probe.free_at_first_write(), std::optional<bool>(true));
    EXPECT_TRUE(probe.str().starts_with("old: version 1 (active)"));
}

}  // namespace
}  // namespace scada::confctl
