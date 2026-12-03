// The history file and start-time recovery (configuration schemas 13.2,
// 13.4, 13.5; decisions D-194, D-196).

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace scada::confcommit {
namespace {

using test_support::COMMIT_MS;
using test_support::HASH_B;
using test_support::sample_request;
using test_support::StoreFixture;
namespace fs = std::filesystem;

constexpr std::int64_t NOW_MS = COMMIT_MS + 60'000;
constexpr std::size_t ZERO_BYTES = 16;

class HistoryTest : public StoreFixture {
protected:
    [[nodiscard]] std::string history_text() const {
        return test_support::file_text(root() / "history");
    }
};

confstore::ResultEntry applied(VersionNumber version) {
    confstore::ResultEntry entry;
    entry.version = version;
    entry.time_ms = COMMIT_MS;
    entry.result = confstore::ApplyState::APPLIED;
    return entry;
}

TEST_F(HistoryTest, ATornTailIsTruncatedBeforeTheNextLine) {
    ASSERT_TRUE(append_history(store(), lock(), applied(1), owner()).ok());
    const std::string first = history_text();
    std::ofstream(root() / "history", std::ios::app | std::ios::binary)
        << R"({"format":"scada-con)";
    ASSERT_TRUE(append_history(store(), lock(), applied(2), owner()).ok());
    const Result<confstore::History> read =
        confstore::read_history(history_text());
    ASSERT_TRUE(read.ok());
    EXPECT_EQ(read.value().entries.size(), 2U);
    EXPECT_FALSE(read.value().torn_tail);
    EXPECT_EQ(history_text().substr(0, first.size()), first);
}

TEST_F(HistoryTest, ALastLineOfZerosIsTruncatedToo) {
    ASSERT_TRUE(append_history(store(), lock(), applied(1), owner()).ok());
    std::string zeros(ZERO_BYTES, '\0');
    zeros.push_back('\n');
    std::ofstream(root() / "history", std::ios::app | std::ios::binary)
        << zeros;
    ASSERT_TRUE(append_history(store(), lock(), applied(2), owner()).ok());
    const Result<confstore::History> read =
        confstore::read_history(history_text());
    ASSERT_TRUE(read.ok());
    EXPECT_EQ(read.value().entries.size(), 2U);
    EXPECT_EQ(history_text().find('\0'), std::string::npos);
}

// A history just under its bound, so that one more line passes it.
std::string full_history() {
    const Result<std::string> line = confstore::write_history_entry(applied(1));
    EXPECT_TRUE(line.ok());
    std::string full;
    while (line.ok() &&
           full.size() + line.value().size() <= confstore::MAX_HISTORY_BYTES) {
        full += line.value();
    }
    return full;
}

TEST_F(HistoryTest, AFullHistoryIsRotated) {
    const std::string full = full_history();
    std::ofstream(root() / "history", std::ios::binary) << full;
    ASSERT_TRUE(append_history(store(), lock(), applied(2), owner()).ok());
    EXPECT_EQ(fs::file_size(root() / "history.1"), full.size());
    const Result<confstore::History> read =
        confstore::read_history(history_text());
    ASSERT_TRUE(read.ok());
    EXPECT_EQ(read.value().entries.size(), 1U);
    const Result<bool> found = has_result(store(), 1);
    ASSERT_TRUE(found.ok());
    EXPECT_TRUE(found.value()) << "history.1 is read too";
}

class RecoverTest : public StoreFixture {
protected:
    Result<RecoveryReport> run() {
        return recover(store(), lock(), NOW_MS, owner());
    }
};

TEST_F(RecoverTest, AnEmptyStoreHasNothingToDo) {
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_TRUE(report.value().removed_entries.empty());
}

TEST_F(RecoverTest, LeftoversAreRemoved) {
    commit_ok(sample_request());
    mark_applied(1);
    fs::create_directory(versions() / "2.tmp");
    fs::create_directory(versions() / "3.del");
    std::ofstream(versions() / "3.del" / "meta.json") << "x";
    std::ofstream(root() / "apply.json.tmp") << "x";
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().removed_entries.size(), 3U);
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    EXPECT_FALSE(fs::exists(root() / "apply.json.tmp"));
}

// A `staging.tmp` that `scadactl config stage` left (13.2, 0.15: the new
// tree before the exchange or the old one after it) is removed with what it
// holds, and `staging/` is kept, also when nothing was committed yet.
TEST_F(RecoverTest, ALeftStagingTmpIsRemovedAndStagingKept) {
    const fs::path left = root() / "staging.tmp";
    fs::create_directories(left / "drivers" / "modbus");
    std::ofstream(left / "system.yaml") << "x";
    std::ofstream(left / "drivers" / "modbus" / "line1.yaml") << "x";
    fs::create_directory(root() / "staging");
    std::ofstream(root() / "staging" / "system.yaml") << "kept";
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok()) << report.status().message();
    EXPECT_EQ(report.value().removed_entries,
              std::vector<std::string>{"staging.tmp"});
    EXPECT_FALSE(fs::exists(left));
    EXPECT_EQ(test_support::file_text(root() / "staging" / "system.yaml"),
              "kept");
}

// A `rechecked.tmp` that an automatic commit left (13.2, 0.16) is removed
// with what it holds, and is never used; `staging/` is kept.
TEST_F(RecoverTest, ALeftRecheckedTmpIsRemovedAndStagingKept) {
    const fs::path left = root() / "rechecked.tmp";
    fs::create_directories(left / "drivers");
    std::ofstream(left / "system.yaml") << "x";
    fs::create_directory(root() / "staging");
    std::ofstream(root() / "staging" / "system.yaml") << "kept";
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok()) << report.status().message();
    EXPECT_EQ(report.value().removed_entries,
              std::vector<std::string>{"rechecked.tmp"});
    EXPECT_FALSE(fs::exists(left));
    EXPECT_EQ(test_support::file_text(root() / "staging" / "system.yaml"),
              "kept");
}

// What checks that died left in `check/` (13.1) is removed after a boot, a
// link as a name, never followed, and a directory with what it holds;
// before anything was ever committed too.
TEST_F(RecoverTest, StaleCheckFilesAreRemoved) {
    const fs::path check = root() / "check";
    fs::create_directory(check);
    std::ofstream(check / "drv-modbus.4242.1.json") << "x";
    const fs::path outside = root() / "outside";
    std::ofstream(outside) << "kept";
    fs::create_symlink(outside, check / "drv-modbus.4242.2.json");
    fs::create_directory(check / "scada-drv-modbus");
    std::ofstream(check / "scada-drv-modbus" / "inner") << "x";
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok()) << report.status().message();
    EXPECT_EQ(report.value().removed_entries.size(), 3U);
    EXPECT_TRUE(fs::is_empty(check));
    EXPECT_EQ(test_support::file_text(outside), "kept");
}

// The recovery a commit runs first (not after a boot) leaves `check/`
// alone: an offline validation may be checking.
TEST_F(RecoverTest, ARecoveryNotAfterABootLeavesTheCheckFiles) {
    const fs::path check = root() / "check";
    fs::create_directory(check);
    std::ofstream(check / "drv-modbus.4242.1.json") << "x";
    const Result<RecoveryReport> report =
        recover(store(), lock(), NOW_MS, owner(), false);
    ASSERT_TRUE(report.ok()) << report.status().message();
    EXPECT_TRUE(report.value().removed_entries.empty());
    EXPECT_TRUE(fs::exists(check / "drv-modbus.4242.1.json"));
}

// A link in the place of `check/` is removed as a name, never followed.
TEST_F(RecoverTest, ALinkInThePlaceOfTheCheckDirectoryIsRemoved) {
    const fs::path outside = root() / "outside";
    fs::create_directory(outside);
    std::ofstream(outside / "kept") << "kept";
    fs::create_directory_symlink(outside, root() / "check");
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok()) << report.status().message();
    EXPECT_EQ(report.value().removed_entries,
              std::vector<std::string>{"check"});
    EXPECT_FALSE(fs::exists(fs::symlink_status(root() / "check")));
    EXPECT_EQ(test_support::file_text(outside / "kept"), "kept");
}

TEST_F(RecoverTest, AStartedVersionThatActiveDoesNotNameIsNotApplied) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    // The power cut came before the rename of active.
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().not_applied, std::vector<VersionNumber>{2});
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, confstore::ApplyState::NOT_APPLIED);
    const std::vector<confstore::HistoryEntry> entries = history();
    const auto* result = std::get_if<confstore::ResultEntry>(&entries.back());
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->version, 2U);
    EXPECT_EQ(result->result, confstore::ApplyState::NOT_APPLIED);
}

TEST_F(RecoverTest, ItsResultIsWrittenOnce) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    ASSERT_TRUE(run().ok());
    const std::size_t after_first = history().size();
    ASSERT_TRUE(run().ok());
    EXPECT_EQ(history().size(), after_first);
}

TEST_F(RecoverTest, AVersionAboveTheLastApplyWithoutAnEntryIsOnlyLogged) {
    commit_ok(sample_request());
    mark_applied(1);
    // Step 2 done, the `started` entry not written: a whole version that
    // nothing reported.
    fs::copy(versions() / "1", versions() / "2", fs::copy_options::recursive);
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().removed_unreported, std::vector<VersionNumber>{2});
    EXPECT_TRUE(report.value().not_applied.empty());
    EXPECT_EQ(version_names(), std::vector<std::string>{"1"});
}

TEST_F(RecoverTest, ARevertingSwitchBackIsCompleted) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    confstore::ApplyRecord record = apply();
    record.state = confstore::ApplyState::REVERTING;
    record.revert_to = 1;
    ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    // The power cut came before `active` went back.
    const Result<RecoveryReport> report = run();
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.value().switched_back_to, std::optional<VersionNumber>(1));
    const Result<VersionNumber> active = store().active_number();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value(), 1U);
    EXPECT_EQ(apply().state, confstore::ApplyState::FAILED);
    // The refused version stays (13.5).
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
    const std::vector<confstore::HistoryEntry> entries = history();
    const auto* result = std::get_if<confstore::ResultEntry>(&entries.back());
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->switched_back_to, std::optional<VersionNumber>(1));
    EXPECT_EQ(result->last_good, std::optional<VersionNumber>(1));
}

TEST_F(RecoverTest, AnUnreadableApplyDeletesNothing) {
    commit_ok(sample_request());
    mark_applied(1);
    fs::create_directory(versions() / "2.tmp");
    std::ofstream(root() / "apply.json", std::ios::trunc) << "damaged";
    EXPECT_EQ(run().status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2.tmp"}));
}

TEST_F(RecoverTest, AMissingApplyBesideResultsDeletesNothing) {
    commit_ok(sample_request());
    mark_applied(1);
    commit_ok(sample_request(HASH_B));
    ASSERT_TRUE(switch_active(store(), lock(), 1).ok());
    fs::remove(root() / "apply.json");
    EXPECT_EQ(run().status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2"}));
}

TEST_F(RecoverTest, ADamagedHistoryDeletesNothing) {
    commit_ok(sample_request());
    mark_applied(1);
    fs::create_directory(versions() / "2.tmp");
    std::ofstream(root() / "history", std::ios::app) << "{}\n{}\n";
    EXPECT_EQ(run().status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_EQ(version_names(), (std::vector<std::string>{"1", "2.tmp"}));
}

}  // namespace
}  // namespace scada::confcommit
