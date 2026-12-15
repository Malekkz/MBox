// A commit's steps 1 to 3, the history, retention and the tree read back
// (configuration schemas 13.2, 13.4; decision D-196).

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/test/socket_path.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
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

using test_support::between;
using test_support::CrashingOps;
using test_support::HASH_A;
using test_support::HASH_B;
using test_support::place_of;
using test_support::sample_request;
using test_support::StoreFixture;
namespace fs = std::filesystem;

constexpr mode_t PERMISSION_BITS = 07777;
constexpr std::size_t KEEP_TWO = 2;

mode_t mode_of(const fs::path& path) {
    struct stat info {};
    EXPECT_EQ(::lstat(path.c_str(), &info), 0) << path;
    return info.st_mode & PERMISSION_BITS;
}

class CommitTest : public StoreFixture {};

TEST_F(CommitTest, TheFirstCommitWritesAWholeVersion) {
    const VersionNumber version = commit_ok(sample_request());
    EXPECT_EQ(version, 1U);
    const Result<confstore::Version> active = store().open_active();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value().number, 1U);
    EXPECT_FALSE(active.value().meta.parent.has_value());
    EXPECT_EQ(active.value().meta.config_hash, HASH_A);
    const fs::path dir = versions() / "1";
    EXPECT_EQ(test_support::file_text(dir / "tree" / "drivers" / "modbus" /
                                      "line1.yaml"),
              "name: line1\n");
    EXPECT_TRUE(fs::exists(dir / "expanded" / "drv-modbus.json"));
    EXPECT_TRUE(fs::exists(dir / "tag-set.json"));
    EXPECT_TRUE(fs::exists(dir / "tag-set-names.json"));
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
}

TEST_F(CommitTest, ModesAreThoseOf13_2) {
    commit_ok(sample_request());
    const fs::path dir = versions() / "1";
    EXPECT_EQ(mode_of(versions()), 02750U);
    for (const fs::path& path :
         {dir, dir / "tree", dir / "tree" / "drivers", dir / "expanded"}) {
        EXPECT_EQ(mode_of(path), 02750U) << path;
    }
    for (const fs::path& path :
         {dir / "meta.json", dir / "tree" / "system.yaml",
          dir / "expanded" / "io.json", root() / "apply.json",
          root() / "history"}) {
        EXPECT_EQ(mode_of(path), 0640U) << path;
    }
}

TEST_F(CommitTest, TheRecordsOfACommit) {
    commit_ok(sample_request());
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.version, 1U);
    EXPECT_EQ(record.state, confstore::ApplyState::STARTED);
    EXPECT_EQ(record.not_installed, std::vector<std::string>{"hist"});
    const std::vector<confstore::HistoryEntry> entries = history();
    ASSERT_EQ(entries.size(), 1U);
    const auto* started = std::get_if<confstore::StartedEntry>(entries.data());
    ASSERT_NE(started, nullptr);
    EXPECT_EQ(started->version, 1U);
    EXPECT_EQ(started->comment, "a change");
    EXPECT_EQ(started->warnings.size(), 1U);
    EXPECT_EQ(started->origin, confstore::Origin::COMMIT);
}

TEST_F(CommitTest, ASecondCommitWaitsForTheFirstsResult) {
    commit_ok(sample_request());
    EXPECT_EQ(commit(store(), lock(), sample_request(HASH_B), owner())
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    mark_applied(1);
    EXPECT_EQ(commit_ok(sample_request(HASH_B)), 2U);
    const Result<confstore::Version> active = store().open_active();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value().meta.parent, std::optional<VersionNumber>(1));
}

TEST_F(CommitTest, ANumberIsNeverGivenTwice) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    mark_applied(2);
    // Version 2 removed: the history still names it.
    ASSERT_TRUE(remove_version(store(), lock(), 2).ok());
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    EXPECT_EQ(commit_ok(sample_request()), 3U);
    // A `.tmp` above every other name counts too.
    mark_applied(3);
    fs::create_directory(versions() / "7.tmp");
    const Result<VersionNumber> next = next_version_number(store());
    ASSERT_TRUE(next.ok());
    EXPECT_EQ(next.value(), 8U);
}

class RequestTest : public StoreFixture {
public:
    void expect_refused(const std::function<void(CommitRequest&)>& change,
                        std::size_t index) {
        CommitRequest request = sample_request();
        change(request);
        EXPECT_EQ(commit(store(), lock(), request, owner()).status().code(),
                  StatusCode::INVALID_ARGUMENT)
            << "change " << index;
        EXPECT_TRUE(version_names().empty()) << "change " << index;
        EXPECT_FALSE(fs::exists(root() / "history")) << "change " << index;
    }
};

TEST_F(RequestTest, ARequestOutsideItsFormWritesNothing) {
    const std::vector<std::function<void(CommitRequest&)>> changes = {
        [](CommitRequest& request) { request.tree.clear(); },
        [](CommitRequest& request) { request.tree[0].path = "../x.yaml"; },
        [](CommitRequest& request) { request.tree[0].path = "/abs.yaml"; },
        [](CommitRequest& request) { request.tree[0].path = ".hidden"; },
        [](CommitRequest& request) { request.tree[0].path = "a//b.yaml"; },
        [](CommitRequest& request) { request.tree[0].path = "a b.yaml"; },
        [](CommitRequest& request) { request.tree.push_back(request.tree[0]); },
        [](CommitRequest& request) {
            request.tree.push_back({"drivers", "a file and a directory"});
        },
        [](CommitRequest& request) { request.expanded[0].process = "drv-io"; },
        [](CommitRequest& request) {
            request.expanded.push_back(request.expanded[0]);
        },
        [](CommitRequest& request) { request.config_hash = "short"; },
        [](CommitRequest& request) { request.comment = "two\nlines"; },
        [](CommitRequest& request) {
            request.origin = confstore::Origin::ROLLBACK;
        },
        [](CommitRequest& request) { request.not_installed = {"nope"}; },
    };
    for (std::size_t i = 0; i < changes.size(); ++i) {
        expect_refused(changes[i], i);
    }
}

TEST_F(CommitTest, WarningsNeverRefuseACommit) {
    CommitRequest request = sample_request();
    request.warnings.assign(confstore::MAX_WARNINGS + 3,
                            std::string(confstore::MAX_WARNING_BYTES * 2, 'w'));
    commit_ok(request);
    const std::vector<confstore::HistoryEntry> entries = history();
    ASSERT_EQ(entries.size(), 1U);
    const auto* started = std::get_if<confstore::StartedEntry>(entries.data());
    ASSERT_NE(started, nullptr);
    EXPECT_EQ(started->warnings.size(), confstore::MAX_WARNINGS);
    EXPECT_EQ(started->warnings_omitted, 3U);
}

TEST_F(CommitTest, AFailedHistoryAppendMovesNothing) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ops.fail_once("open_append history");
    EXPECT_FALSE(
        commit(store(), lock(), sample_request(HASH_B), owner(), ops).ok());
    // The version written in steps 1 and 2 is removed, by way of `.del`.
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    EXPECT_NE(
        std::find(ops.calls().begin(), ops.calls().end(), "rename 2 2.del"),
        ops.calls().end());
    const Result<VersionNumber> active = store().active_number();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value(), 1U);
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, confstore::ApplyState::APPLIED);
    EXPECT_EQ(history().size(), 2U) << "no entry for version 2";
}

TEST_F(CommitTest, StepsComeInTheOrderOf13_4) {
    commit_ok(sample_request());
    mark_applied(1);
    CrashingOps ops;
    ASSERT_TRUE(
        commit(store(), lock(), sample_request(HASH_B), owner(), ops).ok());
    const std::vector<std::string>& calls = ops.calls();
    const std::string sync_root = "sync " + root().filename().string();
    // Step 2: the rename, then versions/ synced, then the history line.
    const std::ptrdiff_t rename_version = place_of(calls, "rename 2.tmp 2");
    const std::ptrdiff_t sync_versions = place_of(calls, "sync versions");
    const std::ptrdiff_t history_line = place_of(calls, "open_append history");
    // Step 3: apply.json renamed, the root synced, then active renamed and
    // the root synced again.
    const std::ptrdiff_t rename_apply =
        place_of(calls, "rename apply.json.tmp apply.json");
    const std::ptrdiff_t rename_active =
        place_of(calls, "rename active.tmp active");
    EXPECT_LT(rename_version, sync_versions);
    EXPECT_LT(sync_versions, history_line);
    EXPECT_LT(history_line, rename_apply);
    EXPECT_LT(rename_apply, rename_active);
    EXPECT_TRUE(between(calls, rename_apply, rename_active, sync_root))
        << "no fsync of the root between the two renames";
    EXPECT_EQ(calls.back(), sync_root);
    // A file is synced before its directory.
    EXPECT_LT(place_of(calls, "sync meta.json"), place_of(calls, "sync 2.tmp"));
}

TEST_F(CommitTest, RetentionKeepsTheNewestTheActiveAndTheCurrent) {
    // Versions 1 (hash A) to 5 (hash B); active 3.
    commit_ok(sample_request(HASH_A));
    mark_applied(1);
    for (int i = 0; i < 4; ++i) {
        const VersionNumber version = commit_ok(sample_request(HASH_B));
        mark_applied(version);
    }
    ASSERT_TRUE(switch_active(store(), lock(), 3).ok());
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), KEEP_TWO, std::string(HASH_A));
    ASSERT_TRUE(removed.ok());
    // Kept: 5 and 4 (the newest two), 3 (active), 1 (the current hash).
    EXPECT_EQ(removed.value(), std::vector<VersionNumber>{2});
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "3", "4", "5"}));
}

// Version 1 cannot be read and is kept; version 4 is active and version 3
// the target a switch back of it would go to (0.17); version 2 goes.
TEST_F(CommitTest, RetentionKeepsWhatItCannotRead) {
    for (VersionNumber version = 1; version <= 4; ++version) {
        commit_ok(sample_request());
        mark_applied(version);
    }
    std::ofstream(versions() / "1" / "meta.json", std::ios::trunc) << "{}";
    const Result<std::vector<VersionNumber>> removed =
        apply_retention(store(), lock(), 1, std::string(HASH_B));
    ASSERT_TRUE(removed.ok());
    EXPECT_EQ(removed.value(), std::vector<VersionNumber>{2});
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "3", "4"}));
}

TEST_F(CommitTest, TheTreeReadsBackForARollback) {
    commit_ok(sample_request());
    const Result<std::vector<TreeFile>> tree = read_tree(store(), 1);
    ASSERT_TRUE(tree.ok());
    std::vector<TreeFile> expected = sample_request().tree;
    std::sort(expected.begin(), expected.end(),
              [](const TreeFile& left, const TreeFile& right) {
                  return left.path < right.path;
              });
    ASSERT_EQ(tree.value().size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(tree.value()[i].path, expected[i].path);
        EXPECT_EQ(tree.value()[i].bytes, expected[i].bytes);
    }
    fs::create_symlink("/etc/passwd", versions() / "1" / "tree" / "link");
    EXPECT_EQ(read_tree(store(), 1).status().code(), StatusCode::DATA_CORRUPT);
}

// #437: a socket in a stored tree cannot be opened (ENXIO). The store now
// gives FAILED_PRECONDITION for it, as for a link, so the tree is damaged,
// not unreadable for an I/O error.
TEST_F(CommitTest, ASocketInAStoredTreeIsADamagedTree) {
    commit_ok(sample_request());
    const std::string path = (versions() / "1" / "tree" / "sock").string();
    {
        const std::optional<std::string> problem =
            scada::test::unix_socket_path_problem(path);
        ASSERT_FALSE(problem.has_value()) << problem.value_or(std::string());
    }
    const int socket_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(socket_fd, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    path.copy(static_cast<char*>(address.sun_path), path.size());
    const int bound =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the socket interface takes every address type through a sockaddr pointer
        bind(socket_fd, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address));
    close(socket_fd);
    ASSERT_EQ(bound, 0);
    const Result<std::vector<TreeFile>> tree = read_tree(store(), 1);
    EXPECT_EQ(tree.status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(tree.status().message(),
              "a stored tree holds a file that is not regular");
}

TEST_F(CommitTest, ARollbackIsANewVersion) {
    commit_ok(sample_request(HASH_A));
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    mark_applied(2);
    CommitRequest rollback = sample_request(HASH_A, "back to 1");
    const Result<std::vector<TreeFile>> tree = read_tree(store(), 1);
    ASSERT_TRUE(tree.ok());
    rollback.tree = tree.value();
    rollback.origin = confstore::Origin::ROLLBACK;
    rollback.rollback_of = 1;
    EXPECT_EQ(commit_ok(rollback), 3U);
    const std::vector<confstore::HistoryEntry> entries = history();
    const auto* started = std::get_if<confstore::StartedEntry>(&entries.back());
    ASSERT_NE(started, nullptr);
    EXPECT_EQ(started->origin, confstore::Origin::ROLLBACK);
    EXPECT_EQ(started->rollback_of, std::optional<VersionNumber>(1));
}

}  // namespace
}  // namespace scada::confcommit
