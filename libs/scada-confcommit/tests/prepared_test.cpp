// A commit of a version its caller wrote into `versions/<n>.tmp`
// (`commit_prepared`; configuration schemas 13.2, 13.4; the review of slice
// 102d, B2 and B3; decision D-210).

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confcommit {
namespace {

using test_support::CrashingOps;
using test_support::file_text;
using test_support::prepared_of;
using test_support::sample_request;
using test_support::StoreFixture;
using test_support::write_prepared;
namespace fs = std::filesystem;

constexpr mode_t PERMISSION_BITS = 07777;

std::vector<std::string> names_in(const fs::path& dir) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Version 1 committed and applied; the tests prepare version 2.
class PreparedTest : public StoreFixture {
protected:
    void SetUp() override {
        StoreFixture::SetUp();
        ASSERT_EQ(commit_ok(sample_request()), 1U);
        mark_applied(1);
    }

    fs::path prepare() { return write_prepared(versions(), 2, 1); }

    Result<CommitOutcome> commit_two(FileOps& ops = system_file_ops()) {
        return commit_prepared(store(), lock(), prepared_of(2), owner(), ops);
    }

    [[nodiscard]] std::string history() const {
        return file_text(root() / "history");
    }
    [[nodiscard]] std::string apply() const {
        return file_text(root() / "apply.json");
    }
};

// The version `active` names, or 0.
VersionNumber active_number_of(const confstore::Store& store) {
    const Result<VersionNumber> active = store.active_number();
    return active.ok() ? active.value() : 0;
}

// Each entry with 13.2's owner and modes, and what was streamed unchanged.
void expect_settled(const fs::path& dir, const StoreOwner& owner) {
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(dir)) {
        struct stat info {};
        ASSERT_EQ(::lstat(entry.path().c_str(), &info), 0);
        EXPECT_EQ(info.st_uid, owner.uid) << entry.path();
        EXPECT_EQ(info.st_gid, owner.gid) << entry.path();
        EXPECT_EQ(info.st_mode & PERMISSION_BITS,
                  S_ISDIR(info.st_mode) ? DIRECTORY_MODE : FILE_MODE)
            << entry.path();
    }
}

// A validated `<n>.tmp` becomes version n, active, with its records. No
// recovery runs inside (B2): one would have removed `2.tmp` as left over.
TEST_F(PreparedTest, AValidatedVersionIsCommitted) {
    prepare();
    const Result<CommitOutcome> outcome = commit_two();
    ASSERT_TRUE(outcome.ok()) << outcome.status().message();
    EXPECT_EQ(outcome.value().version, 2U);
    EXPECT_TRUE(outcome.value().durable);
    EXPECT_EQ(names_in(versions()), (std::vector<std::string>{"1", "2"}));
    const Result<confstore::Version> active = store().open_active();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value().number, 2U);
    EXPECT_EQ(active.value().meta.parent, 1U);
    expect_settled(versions() / "2", owner());
    EXPECT_EQ(file_text(versions() / "2" / "tree" / "drivers" / "modbus" /
                        "line1.yaml"),
              "name: line1\n");
    EXPECT_EQ(file_text(versions() / "2" / "expanded" / "io.json"),
              "{\"expanded\": \"io\"}\n");
    // The `started` entry takes the author, time and comment of meta.json.
    const Result<confstore::History> entries =
        confstore::read_history(history());
    ASSERT_TRUE(entries.ok());
    const auto* started =
        std::get_if<confstore::StartedEntry>(&entries.value().entries.back());
    ASSERT_NE(started, nullptr);
    EXPECT_EQ(started->version, 2U);
    EXPECT_EQ(started->comment, "a change");
    EXPECT_EQ(started->author, (confstore::Author{0, "root"}));
    EXPECT_EQ(started->not_installed, std::vector<std::string>{"hist"});
    const Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(apply());
    ASSERT_TRUE(record.ok());
    EXPECT_EQ(record.value().version, 2U);
    EXPECT_EQ(record.value().previous, 1U);
    EXPECT_EQ(record.value().state, confstore::ApplyState::STARTED);
}

// B3: before the rename, every entry gets its owner and mode and is synced,
// files first, then the directories deepest first, `<n>.tmp` last; nothing
// is created or written: the streamed bytes are never written again.
TEST_F(PreparedTest, OnlyOwnersModesAndSyncsComeBeforeTheRename) {
    prepare();
    CrashingOps ops;
    ASSERT_TRUE(commit_two(ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const auto rename = std::ranges::find(calls, "rename 2.tmp 2");
    ASSERT_NE(rename, calls.end());
    const std::vector<std::string> before(calls.begin(), rename);
    EXPECT_TRUE(std::ranges::all_of(before, [](const std::string& call) {
        return call == "set_owner" || call == "set_mode" ||
               call.starts_with("sync ");
    })) << ::testing::PrintToString(before);
    // 3 files at the top, 3 in the tree and 2 expanded ones; `2.tmp`,
    // `tree`, its 3 directories and `expanded`: three calls each.
    EXPECT_EQ(before.size(), 3U * (8U + 6U));
    ASSERT_FALSE(before.empty());
    EXPECT_EQ(before.back(), "sync 2.tmp");
    const auto last_file_sync = std::ranges::find(before, "sync io.json");
    const auto first_dir_sync =
        std::ranges::find_if(before, [](const std::string& call) {
            return call == "sync modbus" || call == "sync expanded" ||
                   call == "sync drivers" || call == "sync tags";
        });
    EXPECT_LT(last_file_sync, first_dir_sync);
    EXPECT_LT(std::ranges::find(before, "sync modbus"),
              std::ranges::find(before, "sync drivers"));
    EXPECT_LT(std::ranges::find(before, "sync drivers"),
              std::ranges::find(before, "sync tree"));
}

// What makes a prepared version refused, and what each case changes in it.
struct Refusal {
    const char* name;
    std::function<void(const fs::path& dir, const fs::path& root)> change;
    // Removal goes no deeper than a tree may (MAX_TREE_DEPTH): a directory
    // below that is refused but stays, and the next recovery reports it.
    bool removed = true;
};

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

std::string meta_text(VersionNumber version,
                      std::optional<VersionNumber> parent) {
    confstore::Meta meta;
    meta.version = version;
    meta.parent = parent;
    meta.author = {0, "root"};
    meta.time_ms = test_support::COMMIT_MS;
    meta.comment = "a change";
    meta.config_id = std::string(confstore::DIGEST_TEXT_BYTES, 'c');
    meta.config_hash = std::string(test_support::HASH_A);
    meta.expanded_format = "1";
    const Result<std::string> text = confstore::write_meta(meta);
    EXPECT_TRUE(text.ok());
    return text.ok() ? text.value() : std::string();
}

std::vector<Refusal> refusals() {
    return {
        {"an entry more",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "extra", "");
         }},
        {"no names file",
         [](const fs::path& dir, const fs::path&) {
             fs::remove(dir / "tag-set-names.json");
         }},
        {"an expanded file missing",
         [](const fs::path& dir, const fs::path&) {
             fs::remove(dir / "expanded" / "io.json");
         }},
        {"an expanded file more",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "expanded" / "hist.json", "{}");
         }},
        {"a link in the tree",
         [](const fs::path& dir, const fs::path& root) {
             fs::create_symlink(root / "history", dir / "tree" / "other.yaml");
         }},
        {"a link for meta.json",
         [](const fs::path& dir, const fs::path& root) {
             fs::rename(dir / "meta.json", root / "meta-elsewhere");
             fs::create_symlink(root / "meta-elsewhere", dir / "meta.json");
         }},
        {"a hard link in the tree",
         [](const fs::path& dir, const fs::path& root) {
             fs::create_hard_link(dir / "tree" / "system.yaml",
                                  root / "second-name");
         }},
        {"a FIFO in the tree",
         [](const fs::path& dir, const fs::path&) {
             ASSERT_EQ(::mkfifo((dir / "tree" / "pipe.yaml").c_str(), 0600), 0);
         }},
        {"an empty tree",
         [](const fs::path& dir, const fs::path&) {
             fs::remove_all(dir / "tree");
             fs::create_directory(dir / "tree");
         }},
        {"a tree too deep",
         [](const fs::path& dir, const fs::path&) {
             fs::create_directories(dir / "tree" / "drivers" / "modbus" /
                                    "deep");
             write_text(dir / "tree" / "drivers" / "modbus" / "deep" / "x.yaml",
                        "");
         },
         false},
        {"a name outside the tree's",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "tree" / ".hidden", "");
         }},
        {"meta.json of another version",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "meta.json", meta_text(3, 1));
         }},
        {"meta.json with another parent",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "meta.json", meta_text(2, std::nullopt));
         }},
        {"meta.json unreadable",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "meta.json", "{\"format\": \"other\"}\n");
         }},
    };
}

// B3: each case refuses the commit with DATA_CORRUPT and removes `<n>.tmp`;
// the store is as it was.
TEST_F(PreparedTest, APreparedVersionOutsideItsFormIsRefusedAndRemoved) {
    for (const Refusal& refusal : refusals()) {
        SCOPED_TRACE(refusal.name);
        const std::string history_before = history();
        const std::string apply_before = apply();
        const fs::path dir = prepare();
        refusal.change(dir, root());
        EXPECT_EQ(commit_two().status().code(), StatusCode::DATA_CORRUPT);
        const std::vector<std::string> expected =
            refusal.removed ? std::vector<std::string>{"1"}
                            : std::vector<std::string>{"1", "2.tmp"};
        EXPECT_EQ(names_in(versions()), expected);
        EXPECT_EQ(history(), history_before);
        EXPECT_EQ(apply(), apply_before);
        EXPECT_EQ(active_number_of(store()), 1U);
        for (const char* left : {"meta-elsewhere", "second-name"}) {
            fs::remove(root() / left);
        }
        fs::remove_all(versions() / "2.tmp");
    }
}

// A request outside its form names a number that may not be the caller's
// `<n>.tmp`: refused, and nothing is removed.
TEST_F(PreparedTest, ARequestOutsideItsFormRemovesNothing) {
    prepare();
    EXPECT_EQ(commit_prepared(store(), lock(), prepared_of(3), owner())
                  .status()
                  .code(),
              StatusCode::INVALID_ARGUMENT);
    PreparedCommit bad = prepared_of(2);
    bad.processes.emplace_back("Not A Process");
    EXPECT_EQ(commit_prepared(store(), lock(), bad, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    PreparedCommit twice = prepared_of(2);
    twice.processes.push_back(twice.processes.front());
    EXPECT_EQ(commit_prepared(store(), lock(), twice, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(names_in(versions()), (std::vector<std::string>{"1", "2.tmp"}));
    EXPECT_TRUE(commit_two().ok());
}

// An apply that is not finished refuses the commit (APPLY_IN_PROGRESS): the
// caller finishes that record first; `<n>.tmp` is removed.
TEST_F(PreparedTest, AnUnfinishedApplyRefusesTheCommit) {
    confstore::ApplyRecord record;
    record.version = 1;
    record.state = confstore::ApplyState::STARTED;
    record.started_ms = test_support::COMMIT_MS;
    ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    prepare();
    EXPECT_EQ(commit_two().status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
}

// Another store's lock touches nothing, `<n>.tmp` included.
TEST_F(PreparedTest, AnotherStoresLockTouchesNothing) {
    prepare();
    const fs::path other = root() / "other";
    fs::create_directory(other);
    const Result<confstore::Store> theirs =
        confstore::Store::open(other.string());
    ASSERT_TRUE(theirs.ok());
    const Result<confstore::StoreLock> their_lock =
        confstore::StoreLock::acquire(theirs.value(), "test",
                                      std::chrono::milliseconds(0));
    ASSERT_TRUE(their_lock.ok());
    EXPECT_EQ(
        commit_prepared(store(), their_lock.value(), prepared_of(2), owner())
            .status()
            .code(),
        StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(names_in(versions()), (std::vector<std::string>{"1", "2.tmp"}));
}

// A failed call before the rename removes `<n>.tmp`; one after it is the
// commit's, as for `commit`.
TEST_F(PreparedTest, AFailedSettleRemovesThePreparedVersion) {
    prepare();
    CrashingOps ops;
    ops.fail_once("set_mode");
    EXPECT_EQ(commit_two(ops).status().code(), StatusCode::IO_ERROR);
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
    EXPECT_EQ(active_number_of(store()), 1U);
}

}  // namespace
}  // namespace scada::confcommit
