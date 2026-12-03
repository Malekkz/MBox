// A commit of a version its caller wrote into `versions/<n>.tmp`
// (`commit_prepared`; configuration schemas 13.2, 13.4; the review of slice
// 102d, B2 and B3; decision D-210).

#include "commit_fixture.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <string>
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

// What makes a prepared version refused, and what each case changes in it.
struct Refusal {
    const char* name;
    std::function<void(const fs::path& dir, const fs::path& root)> change;
};

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

// The version `active` names, or 0.
VersionNumber active_number_of(const confstore::Store& store) {
    const Result<VersionNumber> active = store.active_number();
    return active.ok() ? active.value() : 0;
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

    // `refusal` made on a prepared version 2: refused, and the store as it
    // was.
    void expect_refused(const Refusal& refusal) {
        SCOPED_TRACE(refusal.name);
        const std::string history_before = history();
        const std::string apply_before = apply();
        refusal.change(prepare(), root());
        EXPECT_EQ(commit_two().status().code(), StatusCode::DATA_CORRUPT);
        EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
        EXPECT_EQ(history(), history_before);
        EXPECT_EQ(apply(), apply_before);
        EXPECT_EQ(active_number_of(store()), 1U);
        for (const char* left : {"meta-elsewhere", "second-name"}) {
            fs::remove(root() / left);
        }
        fs::remove_all(versions() / "2.tmp");
    }

    [[nodiscard]] std::string history() const {
        return file_text(root() / "history");
    }
    [[nodiscard]] std::string apply() const {
        return file_text(root() / "apply.json");
    }
};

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

// The calls before the rename of `2.tmp` among `calls`.
std::vector<std::string> calls_before_rename(
    const std::vector<std::string>& calls) {
    const auto rename = std::ranges::find(calls, "rename 2.tmp 2");
    EXPECT_NE(rename, calls.end());
    return {calls.begin(), rename};
}

// The place of `call` in `calls`, or its size.
std::ptrdiff_t place(const std::vector<std::string>& calls,
                     const std::string& call) {
    return std::ranges::find(calls, call) - calls.begin();
}

// Only owner, mode and sync calls, `2.tmp` last.
void expect_settling_order(const std::vector<std::string>& before) {
    const bool settling_only =
        std::ranges::all_of(before, [](const std::string& call) {
            return call == "set_owner" || call == "set_mode" ||
                   call.starts_with("sync ");
        });
    EXPECT_TRUE(settling_only) << ::testing::PrintToString(before);
    // 3 files at the top, 3 in the tree and 2 expanded ones; `2.tmp`,
    // `tree`, its 3 directories and `expanded`: three calls each.
    EXPECT_EQ(before.size(), 3U * (8U + 6U));
    EXPECT_EQ(place(before, "sync 2.tmp") + 1,
              static_cast<std::ptrdiff_t>(before.size()));
}

// Each directory synced after what it holds.
void expect_deepest_first(const std::vector<std::string>& before) {
    EXPECT_LT(place(before, "sync line1.yaml"), place(before, "sync modbus"));
    EXPECT_LT(place(before, "sync modbus"), place(before, "sync drivers"));
    EXPECT_LT(place(before, "sync drivers"), place(before, "sync tree"));
    EXPECT_LT(place(before, "sync site.yaml"), place(before, "sync tags"));
    EXPECT_LT(place(before, "sync tags"), place(before, "sync tree"));
    EXPECT_LT(place(before, "sync io.json"), place(before, "sync expanded"));
}

// B3: before the rename, every entry gets its owner and mode and is synced
// as soon as it is checked, each directory after what it holds, `<n>.tmp`
// last; nothing is created or written: the streamed bytes are never
// written again.
TEST_F(PreparedTest, OnlyOwnersModesAndSyncsComeBeforeTheRename) {
    prepare();
    CrashingOps ops;
    ASSERT_TRUE(commit_two(ops).ok());
    const std::vector<std::string> before = calls_before_rename(ops.calls());
    expect_settling_order(before);
    expect_deepest_first(before);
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
         }},
        {"a byte of the tree changed after validation",
         [](const fs::path& dir, const fs::path&) {
             write_text(dir / "tree" / "system.yaml", "unit_id: line-2\n");
         }},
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
        expect_refused(refusal);
    }
}

// The probe of the review of PR 257: a `<n>.tmp` too deep for a tree is
// refused and removed, and one left by any writer is removed by recovery;
// the store then takes the next commit.
TEST_F(PreparedTest, ATooDeepVersionNeverBlocksTheStore) {
    fs::path deep = versions() / "7.tmp" / "tree";
    constexpr int LEVELS = 20;
    for (int level = 0; level < LEVELS; ++level) {
        deep /= "d";
    }
    fs::create_directories(deep);
    write_text(deep / "x.yaml", "");
    const Result<RecoveryReport> recovered =
        recover(store(), lock(), test_support::COMMIT_MS, owner(), false);
    ASSERT_TRUE(recovered.ok()) << recovered.status().message();
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
    prepare();
    EXPECT_TRUE(commit_two().ok());
}

// A tree of several hundred files under a soft limit of 64 descriptors:
// the check holds only the directories on the way down open (the review
// of PR 257), for a prepared commit and for one from strings.
TEST_F(PreparedTest, ManyFilesNeedFewDescriptors) {
    constexpr int FILES = 400;
    CommitRequest request = sample_request();
    for (int i = 0; i < FILES; ++i) {
        request.tree.push_back(
            {"tags/t" + std::to_string(i) + ".yaml", "tags: []\n"});
    }
    request.config_id = config_id_of(request.tree);
    write_prepared(versions(), 2, 1, request);
    {
        const test_support::LowFileLimit limit;
        const Result<CommitOutcome> prepared =
            commit_prepared(store(), lock(), prepared_of(2, request), owner());
        ASSERT_TRUE(prepared.ok()) << prepared.status().message();
    }
    mark_applied(2);
    {
        const test_support::LowFileLimit limit;
        const Result<CommitOutcome> from_strings =
            commit(store(), lock(), request, owner());
        ASSERT_TRUE(from_strings.ok()) << from_strings.status().message();
    }
}

// A version number the history already holds is never given again, even
// with nothing of it left in `versions/` (has_entry in the check).
TEST_F(PreparedTest, ANumberTheHistoryHoldsIsRefused) {
    confstore::StartedEntry started;
    started.version = 2;
    started.parent = 1;
    started.author = {0, "root"};
    started.time_ms = test_support::COMMIT_MS;
    started.comment = "a commit whose version is gone";
    ASSERT_TRUE(append_history(store(), lock(), started, owner()).ok());
    prepare();
    EXPECT_EQ(commit_two().status().code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(names_in(versions()), (std::vector<std::string>{"1", "2.tmp"}));
}

// 12.4 step 4: the comment is mandatory, for a prepared commit and for one
// from strings.
TEST_F(PreparedTest, ACommitNeedsAComment) {
    const CommitRequest request = sample_request(test_support::HASH_A, "");
    write_prepared(versions(), 2, 1, request);
    EXPECT_EQ(commit_prepared(store(), lock(), prepared_of(2, request), owner())
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
    EXPECT_EQ(commit(store(), lock(), request, owner()).status().code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
}

// A commit from strings whose `config_id` is not its tree's is refused
// before anything is written.
TEST_F(PreparedTest, AConfigIdThatIsNotTheTreesIsRefused) {
    CommitRequest request = sample_request();
    request.config_id = std::string(confstore::DIGEST_TEXT_BYTES, 'c');
    EXPECT_EQ(commit(store(), lock(), request, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
}

// A tag set with no process of an expanded file: no `expanded/`.
TEST_F(PreparedTest, NoProcessesMeansNoExpandedDirectory) {
    CommitRequest request = sample_request();
    request.expanded.clear();
    write_prepared(versions(), 2, 1, request);
    ASSERT_TRUE(
        commit_prepared(store(), lock(), prepared_of(2, request), owner())
            .ok());
    EXPECT_FALSE(fs::exists(versions() / "2" / "expanded"));
}

// `config_id_of` is the validator's `config_id` (12.8): libscada-conf's
// golden vectors, held here so that the two never part (the review of PR
// 257, S3).
TEST(ConfigIdOf, IsTheValidatorsConfigId) {
    EXPECT_EQ(
        config_id_of({}),
        "35b7f9621679fedafbc3f13a5e02042526e910335de1bab9354aa2c89886ee89");
    EXPECT_EQ(
        config_id_of({{"system.yaml", "a\n"}, {"alarms.yaml", "x"}}),
        "9ee58f3777145710db9cb0ea48e883121179e5f9e82442201580cacfebbe3193");
    EXPECT_EQ(
        config_id_of({{"x_y.yaml", "3"}, {"x/y.yaml", "2"}, {"x.yaml", "1"}}),
        "c4295cb632956ce29c7b03a1ab4d49dc4d4eff4d11b9b01027537b05da68d2b5");
}

// The digest of `tree/` takes the files in byte order of their paths, not
// in the order of the walk, which visits `x/y.yaml` before `x.yaml`
// (`.` 0x2E, `/` 0x2F, `_` 0x5F): a valid tree of that shape commits.
TEST_F(PreparedTest, TheTreeIsDigestedInByteOrder) {
    CommitRequest request = sample_request();
    request.tree.push_back({"x.yaml", "1"});
    request.tree.push_back({"x/y.yaml", "2"});
    request.tree.push_back({"x_y.yaml", "3"});
    request.config_id = config_id_of(request.tree);
    write_prepared(versions(), 2, 1, request);
    const Result<CommitOutcome> outcome =
        commit_prepared(store(), lock(), prepared_of(2, request), owner());
    EXPECT_TRUE(outcome.ok()) << outcome.status().message();
}

// `scada-tagd` is always installed: a commit naming it not installed is
// refused before anything moves, from strings and prepared alike.
TEST_F(PreparedTest, TagdIsNeverNotInstalled) {
    CommitRequest request = sample_request();
    request.not_installed = {"hist", "tagd"};
    EXPECT_EQ(commit(store(), lock(), request, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
    write_prepared(versions(), 2, 1, request);
    const PreparedCommit prepared = prepared_of(2, request);
    EXPECT_EQ(
        commit_prepared(store(), lock(), prepared, owner()).status().code(),
        StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(store().active_number().value(), 1U);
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

// The caller's `<n>.tmp` (D-210): made private and opened, refused when
// the name is taken; discarded with all it holds, a planted file or link
// too, and nothing there is no error.
TEST_F(PreparedTest, APreparedVersionIsMadePrivateAndDiscarded) {
    {
        const Result<Fd> made = make_prepared(store(), lock(), 2, owner());
        ASSERT_TRUE(made.ok()) << made.status().message();
        struct stat info {};
        ASSERT_EQ(::fstat(made.value().get(), &info), 0);
        EXPECT_TRUE(S_ISDIR(info.st_mode));
        // The set-group-id bit comes from `versions/`; no one but the owner
        // has access.
        constexpr mode_t ACCESS_BITS = 0777;
        EXPECT_EQ(info.st_mode & ACCESS_BITS, 0700U);
        EXPECT_EQ(make_prepared(store(), lock(), 2, owner()).status().code(),
                  StatusCode::ALREADY_EXISTS);
    }
    fs::create_directories(versions() / "2.tmp" / "expanded");
    write_text(versions() / "2.tmp" / "expanded" / "io.json", "{}");
    fs::create_symlink(root(), versions() / "2.tmp" / "elsewhere");
    ASSERT_TRUE(discard_prepared(store(), lock(), 2).ok());
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
    EXPECT_TRUE(fs::exists(root() / "history"));
    EXPECT_TRUE(discard_prepared(store(), lock(), 2).ok());
    write_text(versions() / "2.tmp", "not a directory");
    EXPECT_TRUE(discard_prepared(store(), lock(), 2).ok());
    EXPECT_EQ(names_in(versions()), std::vector<std::string>{"1"});
    EXPECT_EQ(make_prepared(store(), lock(), 0, owner()).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

}  // namespace
}  // namespace scada::confcommit
