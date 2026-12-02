// The observer of the apply (configuration schemas 13.5 R3 and G5, 13.6;
// the review of slice 102d, Q1; decision D-210), on a fake report source
// and a fake clock that advances only when the observer waits: 30 s of
// observation run in no real time.

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::confcommit {
namespace {

using confstore::ApplyKind;
using confstore::ApplyState;
using test_support::COMMIT_MS;
using test_support::CrashingOps;
using test_support::sample_request;
using test_support::StoreFixture;
namespace fs = std::filesystem;
using std::chrono::milliseconds;

// Version 2's request: another tree, so another `config_id`.
CommitRequest request_two() {
    CommitRequest request = sample_request(test_support::HASH_B);
    request.tree.front().bytes = "unit_id: line-2\n";
    request.config_id = config_id_of(request.tree);
    return request;
}

// The value of `sys.proc.<p>.config_id` for a request's `config_id`.
std::uint64_t tag_of(const CommitRequest& request) {
    return config_id_tag(request.config_id).value_or(0);
}

// The tag values of version 1's and version 2's `config_id`.
std::uint64_t tag_one() {
    return tag_of(sample_request());
}
std::uint64_t tag_two() {
    return tag_of(request_two());
}

// Times on the fake clock, in ms.
constexpr std::int64_t REPORTED_MS = 500;
constexpr std::int64_t LATE_FOR_A_RELOAD_MS = 2'500;
constexpr std::int64_t IN_A_RESTARTS_LIMIT_MS = 4'000;
constexpr std::int64_t LATE_FOR_A_RESTART_MS = 6'000;
constexpr std::int64_t REFUSED_MS = 300;
constexpr std::int64_t G2_REFUSED_MS = 700;
constexpr std::int64_t STOPPED_MS = 1'200;
constexpr std::int64_t STARTED_BEFORE_MS = -1'800;
constexpr std::int64_t LONG_BEFORE_MS = -60'000;

// A source whose reports a test sets, and changes as time passes.
class FakeSource final : public ReportSource {
public:
    Result<std::vector<std::string>> processes(
        const confstore::Store& /*store*/, VersionNumber /*version*/) override {
        return processes_;
    }
    std::optional<std::string> generation_hash() override {
        ++hash_calls_;
        if (generation_from_call_.has_value() &&
            hash_calls_ >= *generation_from_call_) {
            return std::string(test_support::HASH_A);
        }
        return generation_;
    }
    // From its `call`-th call on, the generation's hash is there.
    void generation_from_call(std::size_t call) {
        generation_from_call_ = call;
    }
    ProcessReading read(const std::string& process) override {
        ++reads_;
        const auto found = readings_.find(process);
        return found == readings_.end() ? ProcessReading{} : found->second;
    }

    void set_processes(std::vector<std::string> processes) {
        processes_ = std::move(processes);
    }
    void set_generation(std::optional<std::string> hash) {
        generation_ = std::move(hash);
    }
    void report(const std::string& process, std::uint64_t config_tag,
                std::int64_t state) {
        readings_[process] = {config_tag, state};
    }
    [[nodiscard]] std::size_t reads() const { return reads_; }

private:
    std::vector<std::string> processes_{"drv-modbus", "hist", "io", "tagd"};
    std::optional<std::string> generation_{std::string(test_support::HASH_A)};
    std::map<std::string, ProcessReading> readings_;
    std::size_t reads_ = 0;
    std::size_t hash_calls_ = 0;
    std::optional<std::size_t> generation_from_call_;
};

// A clock that moves only when the observer waits; at each wait it runs
// what the test scheduled for the time reached.
class FakeClock final : public ObserverClock {
public:
    std::int64_t now_ms() override { return COMMIT_MS + steady_; }
    std::int64_t steady_ms() override { return steady_; }
    void wait(milliseconds duration) override {
        steady_ += duration.count();
        for (auto& [at, action] : schedule_) {
            if (action && at <= steady_) {
                const std::function<void()> run = std::move(action);
                action = nullptr;
                run();
            }
        }
    }
    // Runs `action` once the clock reaches `at_ms`.
    void at(std::int64_t at_ms, std::function<void()> action) {
        schedule_.emplace_back(at_ms, std::move(action));
    }

private:
    std::int64_t steady_ = 0;
    std::vector<std::pair<std::int64_t, std::function<void()>>> schedule_;
};

// Version 1 committed and applied, then version 2 committed with `kind`;
// its apply is `started`, `hist` not installed.
class ObserveTest : public StoreFixture {
protected:
    void SetUp() override {
        StoreFixture::SetUp();
        ASSERT_EQ(commit_ok(sample_request()), 1U);
        mark_applied(1);
        boot_id_ =
            root().parent_path() / (root().filename().string() + "-boot");
        std::ofstream(boot_id_) << "boot-of-this-test\n";
    }
    void TearDown() override { fs::remove(boot_id_); }

    void commit_two(ApplyKind kind) {
        CommitRequest request = request_two();
        request.kind = kind;
        ASSERT_EQ(commit_ok(request), 2U);
    }

    [[nodiscard]] ObserveSetup setup() const {
        ObserveSetup setup;
        setup.refused.path = (root() / "refused.json").string();
        setup.refused.tagd_uid = ::geteuid();
        setup.refused.boot_id_path = boot_id_.string();
        return setup;
    }

    Result<ObservedApply> observe() { return observe(setup()); }
    Result<ObservedApply> observe(const ObserveSetup& with) {
        return observe_apply(store(), lock(), source_, clock_, with, owner());
    }

    // At `at_ms` the new generation is current (G2 ran) and every waited
    // process reports version 2 with `state` in it.
    void all_report_at(std::int64_t at_ms, std::int64_t state = STATE_APPLIED) {
        clock_.at(at_ms, [this, state] {
            source_.set_generation(std::string(test_support::HASH_B));
            for (const char* process : {"drv-modbus", "io", "tagd"}) {
                source_.report(process, tag_two(), state);
            }
        });
    }

    [[nodiscard]] confstore::ApplyRecord apply() const {
        const Result<confstore::ApplyRecord> record =
            confstore::read_apply_record(
                test_support::file_text(root() / "apply.json"));
        EXPECT_TRUE(record.ok());
        return record.ok() ? record.value() : confstore::ApplyRecord{};
    }

    [[nodiscard]] std::vector<confstore::ResultEntry> results_of_two() const {
        const Result<confstore::History> history = confstore::read_history(
            test_support::file_text(root() / "history"));
        EXPECT_TRUE(history.ok());
        return history.ok()
                   ? test_support::results_of(history.value().entries, 2)
                   : std::vector<confstore::ResultEntry>{};
    }

    // A refusal record of `scada-tagd` as 13.5 gives it, for `hash`.
    void write_refusal(std::string_view hash,
                       std::int64_t time_ms = test_support::COMMIT_MS) const {
        const fs::path path = root() / "refused.json";
        std::ofstream(path)
            << R"({"format":"scada-tagd-refused","format_version":"1",)"
            << R"("config_hash":")" << hash
            << R"(","boot_id":"boot-of-this-test","time_ms":")" << time_ms
            << R"(","reason":"shared memory too small"})";
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write |
                                  fs::perms::group_read);
    }

    // The others report version 2 applied, `scada-tagd` reports it in
    // `state`: `incomplete`.
    void expect_incomplete_with_tagd_in(std::int64_t state) {
        source_.report("drv-modbus", tag_two(), STATE_APPLIED);
        source_.report("io", tag_two(), STATE_APPLIED);
        source_.report("tagd", tag_two(), state);
        const Result<ObservedApply> observed = observe();
        ASSERT_TRUE(observed.ok());
        EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    }

    FakeSource& source() { return source_; }
    FakeClock& clock() { return clock_; }

private:
    FakeSource source_;
    FakeClock clock_;
    fs::path boot_id_;
};

TEST(ConfigIdTag, IsTheFirst64Bits) {
    EXPECT_EQ(config_id_tag(std::string(16, '0') + std::string(48, 'f')), 0U);
    EXPECT_EQ(config_id_tag("0123456789abcdef" + std::string(48, '0')),
              0x0123456789abcdefULL);
    EXPECT_FALSE(config_id_tag("0123").has_value());
    EXPECT_FALSE(config_id_tag(std::string(63, '0') + "G").has_value());
    EXPECT_FALSE(config_id_tag(std::string(64, 'A')).has_value());
}

// R3: every process waited for reports the new id with state 1 within
// 2 s: `applied`, recorded in the history (once, last good itself) and in
// `apply.json`; a process not installed is not waited for.
TEST_F(ObserveTest, AReloadReportedInTimeIsApplied) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(REPORTED_MS);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::APPLIED);
    ASSERT_EQ(observed.value().reports.size(), 3U);
    EXPECT_EQ(observed.value().reports.front().process, "drv-modbus");
    EXPECT_EQ(observed.value().reports.front().elapsed_ms,
              static_cast<std::uint64_t>(REPORTED_MS));
    EXPECT_EQ(observed.value().reports.front().config_state, 1U);
    EXPECT_EQ(observed.value().not_installed, std::vector<std::string>{"hist"});
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, ApplyState::APPLIED);
    EXPECT_EQ(record.finished_ms, COMMIT_MS + REPORTED_MS);
    EXPECT_EQ(record.reports, observed.value().reports);
    const std::vector<confstore::ResultEntry> results = results_of_two();
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results.front().result, ApplyState::APPLIED);
    EXPECT_EQ(results.front().last_good, 2U);
    EXPECT_FALSE(results.front().after_restart);
}

// 13.6: the same past the limit is `late`; a restart's limit is the
// generation change limit, 5 s by default.
TEST_F(ObserveTest, TheLimitDecidesAppliedOrLate) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(LATE_FOR_A_RELOAD_MS);
    ASSERT_TRUE(observe().ok());
    EXPECT_EQ(apply().state, ApplyState::LATE);
}

TEST_F(ObserveTest, ARestartWithinItsLimitIsApplied) {
    commit_two(ApplyKind::RESTART);
    all_report_at(IN_A_RESTARTS_LIMIT_MS);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::APPLIED);
}

TEST_F(ObserveTest, ARestartPastItsLimitIsLate) {
    commit_two(ApplyKind::RESTART);
    all_report_at(LATE_FOR_A_RESTART_MS);
    ASSERT_TRUE(observe().ok());
    EXPECT_EQ(apply().state, ApplyState::LATE);
}

// A state next to another `config_id` is an earlier apply's (R3): a stale
// state 2 is never taken for this apply. The process stays unreported,
// named with its last state.
TEST_F(ObserveTest, AStateNextToAnotherIdIsIgnored) {
    commit_two(ApplyKind::RELOAD);
    source().report("drv-modbus", tag_one(), STATE_REFUSED);
    source().report("io", tag_two(), STATE_APPLIED);
    source().report("tagd", tag_two(), STATE_APPLIED);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_EQ(observed.value().elapsed_ms, 30'000U);
    const confstore::ProcessReport& modbus = observed.value().reports.front();
    EXPECT_FALSE(modbus.elapsed_ms.has_value());
    EXPECT_EQ(modbus.config_state, 2U);
}

// A process reporting state 2 for this apply: `failed`; a reload is not
// switched back.
TEST_F(ObserveTest, AStateTwoFailsTheApply) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(REFUSED_MS);
    clock().at(REFUSED_MS,
               [this] { source().report("io", tag_two(), STATE_REFUSED); });
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_EQ(store().active_number().value(), 2U);
}

// One process never reports (here `scada-tagd` hangs in G1, every service
// in state 3): after 30 s `incomplete`, each named with its state, and
// `active` stays (ruling O-19).
TEST_F(ObserveTest, NoReportIn30SecondsIsIncomplete) {
    commit_two(ApplyKind::RESTART);
    source().report("drv-modbus", tag_one(), STATE_WAITING);
    source().report("io", tag_one(), STATE_WAITING);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_EQ(observed.value().reports.front().config_state, 3U);
    EXPECT_FALSE(observed.value().reports.back().config_state.has_value());
    EXPECT_EQ(store().active_number().value(), 2U);
    EXPECT_EQ(apply().state, ApplyState::INCOMPLETE);
}

// G2 refused (13.5): `scada-tagd` reports state 2 with the new id. `active`
// goes back to version 1, through `reverting`; the result is `failed`
// with the version switched back to.
TEST_F(ObserveTest, ARefusedG2IsSwitchedBack) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_one(), STATE_APPLIED);
    clock().at(G2_REFUSED_MS,
               [this] { source().report("tagd", tag_two(), STATE_REFUSED); });
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_EQ(observed.value().switched_back_to, 1U);
    EXPECT_EQ(observed.value().elapsed_ms,
              static_cast<std::uint64_t>(G2_REFUSED_MS));
    EXPECT_EQ(store().active_number().value(), 1U);
    // The refused version stays on disk.
    EXPECT_TRUE(fs::exists(versions() / "2"));
}

// The switch back's records: `apply.json` `failed` with the version it went
// back to, and one result entry naming it.
TEST_F(ObserveTest, ASwitchBackIsRecorded) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_one(), STATE_APPLIED);
    clock().at(G2_REFUSED_MS,
               [this] { source().report("tagd", tag_two(), STATE_REFUSED); });
    ASSERT_TRUE(observe().ok());
    const confstore::ApplyRecord record = apply();
    EXPECT_EQ(record.state, ApplyState::FAILED);
    EXPECT_EQ(record.revert_to, 1U);
    const std::vector<confstore::ResultEntry> results = results_of_two();
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results.front().switched_back_to, 1U);
}

// G2 refused with no generation: a valid record of this boot for the tag
// set of `active` switches back as above.
TEST_F(ObserveTest, ARefusalRecordWithNoGenerationIsSwitchedBack) {
    commit_two(ApplyKind::RESTART);
    source().set_generation(std::nullopt);
    write_refusal(test_support::HASH_B);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_EQ(observed.value().switched_back_to, 1U);
    EXPECT_EQ(observed.value().refusal_reason, "shared memory too small");
    EXPECT_EQ(store().active_number().value(), 1U);
}

// A record for another tag set, or with a generation there, never switches
// back: with no report, `incomplete`, and why the record was not taken.
TEST_F(ObserveTest, ARecordThatDoesNotHoldNeverSwitchesBack) {
    commit_two(ApplyKind::RESTART);
    source().set_generation(std::nullopt);
    write_refusal(test_support::HASH_A);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_NE(observed.value().refusal_ignored, "");
    EXPECT_EQ(store().active_number().value(), 2U);
}

// The generation is looked for again after the record was read (13.5): one
// that appears in between means `scada-tagd` built after all.
TEST_F(ObserveTest, AGenerationAfterTheRecordWins) {
    commit_two(ApplyKind::RESTART);
    source().set_generation(std::nullopt);
    source().generation_from_call(2);
    write_refusal(test_support::HASH_B);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_EQ(store().active_number().value(), 2U);
}

TEST_F(ObserveTest, ARecordBesideAGenerationIsNotTaken) {
    commit_two(ApplyKind::RESTART);
    write_refusal(test_support::HASH_B);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_EQ(store().active_number().value(), 2U);
}

// The probe of the review of PR 258 (S1): a restart that keeps the
// `config_id` (the commit of a changed uid, a retry of the same tree) finds
// the state 2 an earlier refused commit of that id left. Nothing confirms
// it as this apply's: no switch back, and the result is `incomplete`, never
// `failed`.
TEST_F(ObserveTest, AnEarlierRefusalOfTheSameIdIsNotThisOnes) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_two(), STATE_REFUSED);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_EQ(store().active_number().value(), 2U);
}

// A record from before this apply started confirms nothing (S1, b).
TEST_F(ObserveTest, ARecordFromBeforeTheApplyConfirmsNothing) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_two(), STATE_REFUSED);
    write_refusal(test_support::HASH_B, test_support::COMMIT_MS - 1);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_NE(observed.value().refusal_ignored, "");
    EXPECT_EQ(store().active_number().value(), 2U);
}

// A state 2 there from the start is this apply's when a valid refusal
// record of this boot, for the new tag set, written since the apply
// started, confirms it: switched back, `failed`.
TEST_F(ObserveTest, ARecordConfirmsAStateTwoSeenFromTheStart) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_two(), STATE_REFUSED);
    write_refusal(test_support::HASH_B);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_EQ(observed.value().switched_back_to, 1U);
    EXPECT_EQ(observed.value().refusal_reason, "shared memory too small");
    EXPECT_EQ(store().active_number().value(), 1U);
}

// Before the new generation only `scada-tagd`'s state 2 counts: another
// process's state 2 on the old generation is ignored (S2), and the apply
// goes on to `applied`.
TEST_F(ObserveTest, AnotherProcesssStateTwoOnTheOldGenerationIsIgnored) {
    commit_two(ApplyKind::RESTART);
    source().report("tagd", tag_one(), STATE_APPLIED);
    source().report("io", tag_two(), STATE_REFUSED);
    all_report_at(REPORTED_MS);
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::APPLIED);
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_EQ(store().active_number().value(), 2U);
}

// A reload never switches back, whatever `scada-tagd` reports.
TEST_F(ObserveTest, AReloadIsNeverSwitchedBack) {
    commit_two(ApplyKind::RELOAD);
    source().report("tagd", tag_one(), STATE_APPLIED);
    clock().at(G2_REFUSED_MS,
               [this] { source().report("tagd", tag_two(), STATE_REFUSED); });
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_EQ(store().active_number().value(), 2U);
}

// A SIGINT or SIGTERM during the observation: `incomplete` at once, with
// the time taken (the review of slice 102d, Q1).
TEST_F(ObserveTest, AStopRecordsIncompleteAtOnce) {
    commit_two(ApplyKind::RELOAD);
    std::atomic<bool> stop{false};
    clock().at(STOPPED_MS, [&stop] { stop.store(true); });
    ObserveSetup with = setup();
    with.stop = &stop;
    const Result<ObservedApply> observed = observe(with);
    ASSERT_TRUE(observed.ok());
    EXPECT_TRUE(observed.value().stopped);
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
    EXPECT_EQ(observed.value().elapsed_ms,
              static_cast<std::uint64_t>(STOPPED_MS));
    EXPECT_EQ(apply().state, ApplyState::INCOMPLETE);
}

// The window of the command that committed starts at the rename of
// `active`: the time before the observer runs counts.
TEST_F(ObserveTest, TheWindowStartsWhereTheCallerSays) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(REPORTED_MS);
    ObserveSetup with = setup();
    with.start_steady_ms = STARTED_BEFORE_MS;
    const Result<ObservedApply> observed = observe(with);
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().reports.front().elapsed_ms,
              static_cast<std::uint64_t>(REPORTED_MS - STARTED_BEFORE_MS));
    EXPECT_EQ(observed.value().result, ApplyState::LATE);
}

// Nothing to observe: no `started` apply, or one `active` does not name.
TEST_F(ObserveTest, OnlyAStartedApplyOfActiveIsObserved) {
    EXPECT_EQ(observe().status().code(), StatusCode::FAILED_PRECONDITION);
    const Result<std::optional<ObservedApply>> nothing = finish_earlier_apply(
        store(), lock(), source(), clock(), setup(), owner());
    ASSERT_TRUE(nothing.ok());
    EXPECT_FALSE(nothing.value().has_value());
}

// 13.4: an apply an earlier command left `started` is observed again from
// now, the result marked as the caller asks, then the store is free. Its
// times are unknown, and all reports present give `applied` with no claim
// on the limit, here past a reload's 2 s (the review of PR 258).
TEST_F(ObserveTest, AnEarlierApplyIsFinishedFromNow) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(LATE_FOR_A_RELOAD_MS);
    ObserveSetup with = setup();
    with.start_steady_ms = LONG_BEFORE_MS;
    with.after_restart = true;
    const Result<std::optional<ObservedApply>> finished =
        finish_earlier_apply(store(), lock(), source(), clock(), with, owner());
    ASSERT_TRUE(finished.ok()) << finished.status().message();
    const ObservedApply observed = finished.value().value_or(ObservedApply{});
    EXPECT_EQ(observed.version, 2U);
    EXPECT_EQ(observed.result, ApplyState::APPLIED);
    ASSERT_FALSE(observed.reports.empty());
    EXPECT_TRUE(std::ranges::none_of(
        observed.reports, [](const confstore::ProcessReport& report) {
            return report.elapsed_ms.has_value();
        }));
    EXPECT_TRUE(apply().after_restart);
    EXPECT_TRUE(commit(store(), lock(), sample_request(), owner()).ok());
}

// The probe of the review of PR 258 (B1): a restart that keeps the
// `config_id` (here the same tree, another `config_hash`, as the automatic
// commit of a changed uid). The old generation already reports that id
// with state 1; while it is current, nothing counts, and with no new
// generation the apply is `incomplete`, never `applied`.
TEST_F(ObserveTest, OnlyTheOldGenerationIsNotApplied) {
    CommitRequest request = sample_request(test_support::HASH_B);
    request.kind = ApplyKind::RESTART;
    ASSERT_EQ(commit_ok(request), 2U);
    for (const char* process : {"drv-modbus", "io", "tagd"}) {
        source().report(process, tag_one(), STATE_APPLIED);
    }
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::INCOMPLETE);
}

// The same once the new generation is current: the reports count.
TEST_F(ObserveTest, TheNewGenerationsReportsCount) {
    CommitRequest request = sample_request(test_support::HASH_B);
    request.kind = ApplyKind::RESTART;
    ASSERT_EQ(commit_ok(request), 2U);
    for (const char* process : {"drv-modbus", "io", "tagd"}) {
        source().report(process, tag_one(), STATE_APPLIED);
    }
    clock().at(REPORTED_MS, [this] {
        source().set_generation(std::string(test_support::HASH_B));
    });
    const Result<ObservedApply> observed = observe();
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().result, ApplyState::APPLIED);
}

// A refusal seen, then a stop: `failed`, which is final, not `incomplete`
// (the review of PR 258, S1).
TEST_F(ObserveTest, ARefusalBeforeAStopIsFailed) {
    commit_two(ApplyKind::RELOAD);
    source().report("io", tag_two(), STATE_REFUSED);
    std::atomic<bool> stop{false};
    clock().at(STOPPED_MS, [&stop] { stop.store(true); });
    ObserveSetup with = setup();
    with.stop = &stop;
    const Result<ObservedApply> observed = observe(with);
    ASSERT_TRUE(observed.ok());
    EXPECT_TRUE(observed.value().stopped);
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
}

// States 0 (loading) and 3 (waiting) next to the new `config_id` are no
// report: the apply is not `applied`.
TEST_F(ObserveTest, LoadingIsNoReport) {
    commit_two(ApplyKind::RELOAD);
    expect_incomplete_with_tagd_in(STATE_LOADING);
}

TEST_F(ObserveTest, WaitingIsNoReport) {
    commit_two(ApplyKind::RELOAD);
    expect_incomplete_with_tagd_in(STATE_WAITING);
}

// The history's result is written before `apply.json`: a failure between
// the two leaves the result in the history and the apply `started`, which
// the next command finishes without writing the result twice (D-196).
TEST_F(ObserveTest, TheHistoryIsWrittenBeforeApplyJson) {
    commit_two(ApplyKind::RELOAD);
    all_report_at(REPORTED_MS);
    CrashingOps ops;
    ops.fail_once("create apply.json.tmp");
    EXPECT_FALSE(
        observe_apply(store(), lock(), source(), clock(), setup(), owner(), ops)
            .ok());
    EXPECT_EQ(results_of_two().size(), 1U);
    EXPECT_EQ(apply().state, ApplyState::STARTED);
}

// `scada-tagd` named as not installed: no result is recorded, since every
// result would then come with no report.
TEST_F(ObserveTest, TagdNotInstalledIsRefused) {
    commit_two(ApplyKind::RELOAD);
    confstore::ApplyRecord record = apply();
    record.not_installed = {"hist", "tagd"};
    ASSERT_TRUE(write_apply(store(), lock(), record, owner()).ok());
    EXPECT_EQ(observe().status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_TRUE(results_of_two().empty());
}

// The first version has nothing to go back to: a refused G2 is `failed`,
// and nothing moves.
class FirstObserveTest : public StoreFixture {};

TEST_F(FirstObserveTest, ARefusedFirstVersionIsFailedInPlace) {
    CommitRequest request = sample_request();
    request.kind = ApplyKind::RESTART;
    ASSERT_EQ(commit_ok(request), 1U);
    FakeSource source;
    FakeClock clock;
    // `scada-tagd` loading version 1, then refusing it.
    source.report("tagd", tag_one(), STATE_LOADING);
    clock.at(G2_REFUSED_MS,
             [&source] { source.report("tagd", tag_one(), STATE_REFUSED); });
    const Result<ObservedApply> observed =
        observe_apply(store(), lock(), source, clock, {}, owner());
    ASSERT_TRUE(observed.ok()) << observed.status().message();
    EXPECT_EQ(observed.value().result, ApplyState::FAILED);
    EXPECT_FALSE(observed.value().switched_back_to.has_value());
    EXPECT_EQ(store().active_number().value(), 1U);
}

// A store of its own for one cut of the switch back: version 1 applied,
// version 2 committed as a restart, its apply `started`.
class SwitchBackCut : public StoreFixture {
public:
    void TestBody() override {}
    // Version 2 committed, then its switch back stopped after `steps`
    // calls (all of them with none); returns the calls a whole one makes.
    std::size_t cut(std::optional<std::size_t> steps) {
        StoreFixture::SetUp();
        EXPECT_EQ(commit_ok(sample_request()), 1U);
        mark_applied(1);
        CommitRequest request = request_two();
        request.kind = ApplyKind::RESTART;
        EXPECT_EQ(commit_ok(request), 2U);
        confstore::ApplyRecord record = apply_record();
        record.finished_ms = COMMIT_MS + 1;
        CrashingOps ops(steps);
        static_cast<void>(switch_back(store(), lock(), record, owner(), ops));
        return ops.steps();
    }
    // The next start's recovery.
    void recover_as_next_start() {
        reopen();
        const Result<RecoveryReport> recovered =
            recover(store(), lock(), COMMIT_MS + 2, owner());
        EXPECT_TRUE(recovered.ok()) << recovered.status().message();
    }
    [[nodiscard]] confstore::ApplyRecord apply_record() const {
        const Result<confstore::ApplyRecord> record =
            confstore::read_apply_record(
                test_support::file_text(root() / "apply.json"));
        return record.ok() ? record.value() : confstore::ApplyRecord{};
    }
    [[nodiscard]] std::size_t results_of_two() const {
        const Result<confstore::History> history = confstore::read_history(
            test_support::file_text(root() / "history"));
        return history.ok()
                   ? test_support::results_of(history.value().entries, 2).size()
                   : 0;
    }
    using StoreFixture::store;
};

// After a cut and the next start's recovery: before `reverting` reached the
// disk, the apply is still `started` for version 2, which `active` names,
// an observation's to finish; from then on, recovery completed the switch
// back, `active` on version 1 and one result `failed`.
void expect_finished(SwitchBackCut& cut) {
    if (cut.apply_record().state == ApplyState::STARTED) {
        EXPECT_EQ(cut.store().active_number().value(), 2U);
        EXPECT_EQ(cut.results_of_two(), 0U);
        return;
    }
    EXPECT_EQ(cut.store().active_number().value(), 1U);
    EXPECT_EQ(cut.apply_record().state, ApplyState::FAILED);
    EXPECT_EQ(cut.results_of_two(), 1U);
}

// The switch back stopped after each of its calls, then the next start's
// recovery.
TEST(SwitchBack, EveryStepIsFinishedByRecovery) {
    const std::size_t total = SwitchBackCut().cut(std::nullopt);
    ASSERT_GT(total, 0U);
    for (std::size_t steps = 0; steps <= total; ++steps) {
        SCOPED_TRACE("stopped after " + std::to_string(steps) + " steps");
        SwitchBackCut cut;
        cut.cut(steps);
        cut.recover_as_next_start();
        expect_finished(cut);
    }
}

}  // namespace
}  // namespace scada::confcommit
