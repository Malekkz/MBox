// The boot oneshots without children (configuration schemas 13, 0.16;
// decision D-215): `--observe`'s switch back at boot, its exit statuses and
// their MESSAGE_IDs, an apply observed after the boot, and `--recover` on a
// store that holds a version. The first commit, with real children, is in
// validate_process_test.cpp.

#include "commit_fixture.h"
#include "confctl_fixture.h"

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validation_child.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/boot.h"
#include "scada/confctl/commands.h"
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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confctl {
namespace {

namespace fs = std::filesystem;
using test_support::ConfctlFixture;
using test_support::NOW_MS;

constexpr std::string_view BOOT = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr std::string_view OTHER_BOOT = "1f8fad5b-d9cb-469f-a165-70867728950e";
// The `config_hash` of version 1 and of version 2.
std::string hash_one() {
    std::string hash(confstore::DIGEST_TEXT_BYTES, 'a');
    return hash;
}
std::string hash_two() {
    std::string hash(confstore::DIGEST_TEXT_BYTES, 'b');
    return hash;
}
// That of version 3, in a cascade.
std::string hash_three() {
    std::string hash(confstore::DIGEST_TEXT_BYTES, 'c');
    return hash;
}
constexpr std::int64_t OBSERVED_MS = 30'000;
constexpr std::chrono::seconds FLUSH_WAIT{5};

// One record as the sink got it.
struct Logged {
    LogLevel level = LogLevel::INFO;
    std::string message;
    std::vector<std::pair<std::string, std::string>> fields;
};

// The value of `logged`'s field `key`, empty if it has none.
std::string field_of(const Logged& logged, std::string_view key) {
    for (const auto& [name, value] : logged.fields) {
        if (name == key) {
            return value;
        }
    }
    return {};
}

// Keeps every record, for the test to read after a flush.
class KeepingSink final : public LogSink {
public:
    explicit KeepingSink(std::shared_ptr<std::vector<Logged>> kept)
        : kept_(std::move(kept)) {}

    Status write(const LogRecord& record) noexcept override {
        try {
            Logged logged{.level = record.level,
                          .message = std::string(record.message),
                          .fields = {}};
            for (const LogField& field : record.fields) {
                logged.fields.emplace_back(field.key, field.value);
            }
            const std::lock_guard guard(mutex_);
            kept_->push_back(std::move(logged));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    std::mutex mutex_;
    std::shared_ptr<std::vector<Logged>> kept_;
};

// The uid of `scada-tagd` in these tests.
constexpr std::uint32_t TAGD_UID = 900;

// A valid tag set of `scada-tagd` alone, with TAGD_UID.
std::string tag_set_text() {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_UID}};
    std::string detail;
    const Result<std::string> text =
        scada::tag::write_tag_set_json(set, detail);
    EXPECT_TRUE(text.ok()) << detail;
    return text.ok() ? text.value() : std::string();
}

// A commit of a one-file tree with `hash` as its `config_hash`.
void commit_tree(const confstore::Store& store,
                 const confstore::StoreLock& lock,
                 const confcommit::StoreOwner& owner, const std::string& hash,
                 const std::string& text) {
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
    ASSERT_TRUE(confcommit::commit(store, lock, request, owner).ok());
}

// Records the result of the apply `apply.json` names.
void record_result(const confstore::Store& store,
                   const confstore::StoreLock& lock,
                   const confcommit::StoreOwner& owner,
                   confstore::ApplyState result) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    ASSERT_TRUE(text.ok());
    Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(text.value());
    ASSERT_TRUE(record.ok());
    confstore::ApplyRecord done = std::move(record).value();
    done.state = result;
    done.finished_ms = done.started_ms + OBSERVED_MS;
    ASSERT_TRUE(confcommit::record_apply_result(store, lock, done, owner).ok());
}

class BootObserve : public ConfctlFixture {
protected:
    void SetUp() override {
        ConfctlFixture::SetUp();
        context().users = &users_;
        context().refused.boot_id_path =
            (store().parent_path() / "boot_id").string();
        std::ofstream(context().refused.boot_id_path) << BOOT << "\n";
        Result<Logger> made = Logger::create(
            std::make_unique<KeepingSink>(kept_),
            LoggerOptions{.component = "scada-conf-test",
                          .min_level = LogLevel::DEBUG,
                          .queue_capacity = LOG_DEFAULT_QUEUE_CAPACITY});
        ASSERT_TRUE(made.ok());
        log_.emplace(std::move(made).value());
    }

    // Version 1, `applied` when `one_applied`, then version 2, the active
    // one, recorded `incomplete`: final, as after a hung scada-tagd or a
    // refusal reported before the observer's first read.
    void make_refused(bool one_applied = true) {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        commit_tree(store.value(), lock.value(), context().owner, hash_one(),
                    "unit: {}\n");
        record_result(store.value(), lock.value(), context().owner,
                      one_applied ? confstore::ApplyState::APPLIED
                                  : confstore::ApplyState::INCOMPLETE);
        commit_tree(store.value(), lock.value(), context().owner, hash_two(),
                    "unit: { id: two }\n");
        record_result(store.value(), lock.value(), context().owner,
                      confstore::ApplyState::INCOMPLETE);
    }

    void make_cascade();
    void make_three_applied();
    void next_boot_refuses_two();

    // scada-tagd's refusal record of the tag set `hash` in boot `boot`.
    void write_refusal(const std::string& hash = hash_two(),
                       std::string_view boot = BOOT) {
        const fs::path path = context().refused.path;
        std::ofstream(path, std::ios::trunc)
            << R"({"format":"scada-tagd-refused","format_version":"1",)"
            << R"("config_hash":")" << hash << R"(","boot_id":")" << boot
            << R"(","time_ms":"1764633600000","reason":"too small"})" << "\n";
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write |
                                  fs::perms::group_read);
    }

    int observe() {
        const int code = run_observe(context(), log());
        EXPECT_TRUE(log().flush(FLUSH_WAIT).ok());
        return code;
    }

    [[nodiscard]] Logger& log() {
        if (!log_.has_value()) {
            std::abort();
        }
        return log_.value();
    }

    // The records logged with `message_id`.
    [[nodiscard]] std::vector<Logged> with_id(
        std::string_view message_id) const {
        std::vector<Logged> found;
        for (const Logged& logged : *kept_) {
            if (field_of(logged, "MESSAGE_ID") == message_id) {
                found.push_back(logged);
            }
        }
        return found;
    }

    [[nodiscard]] confstore::VersionNumber active() const {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        EXPECT_TRUE(store.ok());
        if (!store.ok()) {
            return 0;
        }
        const Result<confstore::VersionNumber> number =
            store.value().active_number();
        EXPECT_TRUE(number.ok());
        return number.ok() ? number.value() : 0;
    }

    // The `switch_back` entries of the history.
    [[nodiscard]] std::size_t switch_backs() const {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        if (!store.ok()) {
            return 0;
        }
        const Result<std::string> text =
            confstore::read_file_at(store.value().descriptor(), "history",
                                    confstore::MAX_HISTORY_BYTES);
        if (!text.ok()) {
            return 0;
        }
        const Result<confstore::History> history =
            confstore::read_history(text.value());
        if (!history.ok()) {
            return 0;
        }
        std::size_t count = 0;
        for (const confstore::HistoryEntry& entry : history.value().entries) {
            count += std::holds_alternative<confstore::SwitchBackEntry>(entry)
                         ? 1U
                         : 0U;
        }
        return count;
    }

private:
    std::shared_ptr<std::vector<Logged>> kept_ =
        std::make_shared<std::vector<Logged>>();
    std::optional<Logger> log_;
    // The unit's users: the uid the tag sets of these tests hold.
    conf::FixedUidLookup users_{
        std::map<std::string, std::uint32_t, std::less<>>{
            {"scada-tagd", TAGD_UID}}};
};

// The owner's rule (13.5, 0.16): a version whose result is final, refused
// by scada-tagd at boot, goes back to the newest applied version, once per
// boot.
TEST_F(BootObserve, ARefusedVersionIsSwitchedBackOncePerBoot) {
    make_refused();
    write_refusal();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 1U);
    EXPECT_EQ(switch_backs(), 1U);
    const std::vector<Logged> done = with_id(MESSAGE_SWITCHED_BACK);
    ASSERT_EQ(done.size(), 1U);
    EXPECT_EQ(done[0].level, LogLevel::NOTICE);
    EXPECT_EQ(field_of(done[0], "VERSION"), "2");
    EXPECT_EQ(field_of(done[0], "TARGET"), "1");
    // The same boot: active named version 2 again, and nothing moves.
    write_refusal(hash_two());
    {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        ASSERT_TRUE(
            confcommit::switch_active(store.value(), lock.value(), 2).ok());
    }
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 1U);
}

// The lead's case (#102, after PR 258's second delta): a refusal that
// scada-tagd reported before the observer's first read, with no record,
// was recorded `incomplete` and not switched back; at the next boot,
// `--observe` with a valid record for active's tag set switches back.
TEST_F(BootObserve, AnIncompleteRefusalIsSwitchedBackAtTheNextBoot) {
    make_refused();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    write_refusal();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 1U);
}

// No switch back while a generation exists (13.5), or for a record of
// another boot or another tag set: anything but a valid record is none.
TEST_F(BootObserve, OnlyAValidRecordWithNoGenerationSwitches) {
    make_refused();
    write_refusal();
    reports().set_generation(hash_two());
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    reports().set_generation(std::nullopt);
    write_refusal(hash_two(), OTHER_BOOT);
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    write_refusal(hash_one());
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 0U);
}

// No version ever applied: no target, exit 3 with its MESSAGE_ID (13).
TEST_F(BootObserve, NoTargetIsExitThree) {
    make_refused(/*one_applied=*/false);
    write_refusal();
    EXPECT_EQ(observe(), BOOT_NO_TARGET);
    EXPECT_EQ(active(), 2U);
    const std::vector<Logged> logged = with_id(MESSAGE_NO_TARGET);
    ASSERT_EQ(logged.size(), 1U);
    EXPECT_EQ(logged[0].level, LogLevel::ERROR);
    EXPECT_EQ(field_of(logged[0], "VERSION"), "2");
}

// A history entry that cannot be written moves nothing: exit 5 with its
// MESSAGE_ID (the owner's ruling of 2026-12-03).
TEST_F(BootObserve, AnUnrecordedSwitchIsExitFive) {
    make_refused();
    write_refusal();
    confcommit::test_support::CrashingOps ops;
    ops.fail_once("open_append history");
    context().ops = &ops;
    EXPECT_EQ(observe(), BOOT_NOT_RECORDED);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 0U);
    ASSERT_EQ(with_id(MESSAGE_NOT_RECORDED).size(), 1U);
}

// A cascade (0.16): the target is the newest applied version other than the
// refused one; refused too at the next boot, it goes one further.
// Version 1 applied, version 2 applied after all, version 3 active and
// refused at this boot: the start of a cascade.
void BootObserve::make_cascade() {
    make_refused();
    const Result<confstore::Store> store =
        confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store.value(), "test", std::chrono::milliseconds(0));
    ASSERT_TRUE(lock.ok());
    ASSERT_TRUE(confcommit::switch_active(store.value(), lock.value(), 2).ok());
    confstore::ResultEntry applied;
    applied.version = 2;
    applied.time_ms = NOW_MS;
    applied.result = confstore::ApplyState::APPLIED;
    ASSERT_TRUE(confcommit::append_history(store.value(), lock.value(), applied,
                                           context().owner)
                    .ok());
    commit_tree(store.value(), lock.value(), context().owner, hash_three(),
                "unit: { id: three }\n");
    record_result(store.value(), lock.value(), context().owner,
                  confstore::ApplyState::INCOMPLETE);
    write_refusal(hash_three());
}

// The next boot, in which scada-tagd refused version 2.
void BootObserve::next_boot_refuses_two() {
    std::ofstream(context().refused.boot_id_path, std::ios::trunc)
        << OTHER_BOOT << "\n";
    write_refusal(hash_two(), OTHER_BOOT);
}

TEST_F(BootObserve, ACascadeGoesOneVersionFurtherEachBoot) {
    make_cascade();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    next_boot_refuses_two();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 1U);
    EXPECT_EQ(switch_backs(), 2U);
}

// The PR 270 review: in a cascade whose older target retention removed,
// there is no target: exit 3 with its MESSAGE_ID, not exit 1 and a restart
// loop, and nothing is written (13.5).
TEST_F(BootObserve, ACascadeWhoseTargetIsGoneIsExitThree) {
    make_cascade();
    EXPECT_EQ(observe(), BOOT_OK);
    ASSERT_EQ(active(), 2U);
    {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        ASSERT_TRUE(
            confcommit::remove_version(store.value(), lock.value(), 1).ok());
    }
    next_boot_refuses_two();
    EXPECT_EQ(observe(), BOOT_NO_TARGET);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 1U);
    const std::vector<Logged> logged = with_id(MESSAGE_NO_TARGET);
    ASSERT_EQ(logged.size(), 1U);
    EXPECT_EQ(logged[0].level, LogLevel::ERROR);
    EXPECT_EQ(field_of(logged[0], "VERSION"), "2");
}

// Versions 1, 2 and 3 applied, 3 active and refused at this boot: two
// boots of refusals in a row then decide whether a cascade alternates.
void BootObserve::make_three_applied() {
    const Result<confstore::Store> store =
        confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store.value(), "test", std::chrono::milliseconds(0));
    ASSERT_TRUE(lock.ok());
    commit_tree(store.value(), lock.value(), context().owner, hash_one(),
                "unit: {}\n");
    record_result(store.value(), lock.value(), context().owner,
                  confstore::ApplyState::APPLIED);
    commit_tree(store.value(), lock.value(), context().owner, hash_two(),
                "unit: { id: two }\n");
    record_result(store.value(), lock.value(), context().owner,
                  confstore::ApplyState::APPLIED);
    commit_tree(store.value(), lock.value(), context().owner, hash_three(),
                "unit: { id: three }\n");
    record_result(store.value(), lock.value(), context().owner,
                  confstore::ApplyState::APPLIED);
    write_refusal(hash_three());
}

// The owner's ruling (a) of 2026-12-03 (0.17): 3 refused goes back to 2;
// 2 refused at the next boot goes back to 1, not to 3, which was refused
// before. With 0.16's rule the unit would alternate between 3 and 2.
TEST_F(BootObserve, ACascadeNeverGoesBackToARefusedVersion) {
    make_three_applied();
    EXPECT_EQ(observe(), BOOT_OK);
    ASSERT_EQ(active(), 2U);
    next_boot_refuses_two();
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 1U);
    EXPECT_EQ(switch_backs(), 2U);
}

// The same with version 1 gone: no target, exit 3 with its MESSAGE_ID.
TEST_F(BootObserve, ACascadeWithOnlyRefusedVersionsLeftIsExitThree) {
    make_three_applied();
    EXPECT_EQ(observe(), BOOT_OK);
    ASSERT_EQ(active(), 2U);
    {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        ASSERT_TRUE(
            confcommit::remove_version(store.value(), lock.value(), 1).ok());
    }
    next_boot_refuses_two();
    EXPECT_EQ(observe(), BOOT_NO_TARGET);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(with_id(MESSAGE_NO_TARGET).size(), 1U);
}

// At most one switch back per boot (13.5, the 0.16 erratum): the target,
// refused in the same boot, stays, and a restarted --observe writes nothing.
TEST_F(BootObserve, ASecondRefusalInTheSameBootDoesNothing) {
    make_cascade();
    EXPECT_EQ(observe(), BOOT_OK);
    ASSERT_EQ(active(), 2U);
    write_refusal(hash_two());
    EXPECT_EQ(observe(), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 1U);
}

// A switch back at boot left `reverting_at_boot` by a crash, whose entry the
// finisher cannot write either: nothing moves, exit 5 (13.5, 0.16).
TEST_F(BootObserve, AFinisherThatCannotRecordMovesNothing) {
    make_refused();
    {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        confcommit::test_support::CrashingOps cut;
        cut.fail_next_after("rename apply.json.tmp apply.json");
        static_cast<void>(confcommit::switch_back_at_boot(
            store.value(), lock.value(),
            confcommit::BootSwitchRequest{.refused = 2,
                                          .target = 1,
                                          .boot_id = std::string(BOOT),
                                          .now_ms = NOW_MS,
                                          .before_first_write = {}},
            context().owner, cut));
    }
    confcommit::test_support::CrashingOps ops;
    ops.fail_once("open_append history");
    context().ops = &ops;
    EXPECT_EQ(observe(), BOOT_NOT_RECORDED);
    EXPECT_EQ(active(), 2U);
    EXPECT_EQ(switch_backs(), 0U);
    EXPECT_EQ(with_id(MESSAGE_NOT_RECORDED).size(), 1U);
}

// The uids of `scada-tagd` and `scada-io` in the uid check's tests.
constexpr std::uint32_t TAGD_ID = 900;
constexpr std::uint32_t IO_ID = 907;

// What the uid check finds for a tag set of tagd and io, against `users`.
std::vector<std::string> changes_with(
    std::map<std::string, std::uint32_t, std::less<>> users) {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_ID},
                     {.name = "io", .uid = IO_ID}};
    const conf::FixedUidLookup lookup(std::move(users));
    const Result<std::vector<std::string>> changed = changed_uids(lookup, set);
    EXPECT_TRUE(changed.ok());
    return changed.ok() ? changed.value() : std::vector<std::string>{};
}

// The uid check (13.2, 0.16): the same uids are no change; another uid is.
// The `TimeoutStartSec=` of `unit` in deploy/systemd, in seconds; nullopt
// when the file lacks the line or holds another form.
std::optional<std::uint64_t> start_timeout_of(std::string_view unit) {
    std::ifstream file(fs::path(SCADA_CONFCTL_UNIT_DIR) / std::string(unit));
    constexpr std::string_view KEY = "TimeoutStartSec=";
    std::optional<std::uint64_t> found;
    for (std::string line; std::getline(file, line);) {
        if (!line.starts_with(KEY) || !line.ends_with('s')) {
            continue;
        }
        const std::string digits =
            line.substr(KEY.size(), line.size() - KEY.size() - 1);
        if (digits.empty() ||
            digits.find_first_not_of("0123456789") != std::string::npos ||
            found.has_value()) {
            return std::nullopt;
        }
        found = std::stoull(digits);
    }
    return found;
}

TEST(BootTimes, TheUnitsCarryTheTimeoutsOfThisBuild) {
    const BootTimes times = boot_times();
    EXPECT_EQ(start_timeout_of("scada-conf-recover.service.in"),
              std::optional<std::uint64_t>(times.recover));
    EXPECT_EQ(start_timeout_of("scada-conf-observe.service.in"),
              std::optional<std::uint64_t>(times.observe));
}

TEST(BootTimes, EachCoversTheLimitsItWaitsFor) {
    const LockTimes locks = lock_times();
    const BootTimes times = boot_times();
    EXPECT_GT(times.allowance, 0U);
    // The host lock's wait (13.1), once before each run of the child or of
    // the checks.
    EXPECT_EQ(times.host_lock_wait, 60U);
    // A first commit: the store lock, the host lock, the child and the
    // checks.
    EXPECT_EQ(times.recover, locks.store_lock_wait + times.host_lock_wait +
                                 locks.validate_host_hold + times.allowance);
    // The automatic commit is observed, and the driver checks come after it
    // under the host lock again.
    EXPECT_EQ(times.observe, times.recover + locks.earlier_observation +
                                 locks.observation + times.host_lock_wait +
                                 locks.checks);
}

// The users `deploy/sysusers.d/scada-processes.conf` defines, in its order.
std::vector<std::string> sysusers_users() {
    std::ifstream file(SCADA_CONFCTL_SYSUSERS_FILE);
    std::vector<std::string> users;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("u ")) {
            users.push_back(line.substr(2, line.find(' ', 2) - 2));
        }
    }
    return users;
}

// The PR 272 review: the install tree creates the user of every process
// of 12.2, of later phases too, so that the first commit finds them all
// (12.2; a missing one is CF-1005).
TEST(SystemUsers, EveryProcessOfTheUnitHasItsUser) {
    std::vector<std::string> expected;
    for (const std::string& process : conf::unit_processes()) {
        expected.push_back("scada-" + process);
    }
    std::vector<std::string> users = sysusers_users();
    std::ranges::sort(expected);
    std::ranges::sort(users);
    EXPECT_EQ(users, expected);
}

TEST(ChangedUids, AnotherUidIsAChange) {
    EXPECT_TRUE(
        changes_with({{"scada-tagd", TAGD_ID}, {"scada-io", IO_ID}}).empty());
    EXPECT_EQ(changes_with({{"scada-tagd", TAGD_ID}, {"scada-io", IO_ID + 1}}),
              std::vector<std::string>{"io: 907 -> 908"});
}

// A missing user, uid 0, a uid past the largest and a shared uid count as
// changed, with the checks of stage 6.
TEST(ChangedUids, WhatStageSixRefusesIsAChange) {
    constexpr std::uint32_t NO_UID = 0xFFFF'FFFFU;
    EXPECT_EQ(changes_with({{"scada-tagd", TAGD_ID}}).size(), 1U);
    EXPECT_EQ(changes_with({{"scada-tagd", TAGD_ID}, {"scada-io", 0}}).size(),
              1U);
    EXPECT_EQ(
        changes_with({{"scada-tagd", TAGD_ID}, {"scada-io", NO_UID}}).size(),
        1U);
    EXPECT_EQ(
        changes_with({{"scada-tagd", TAGD_ID}, {"scada-io", TAGD_ID}}).size(),
        1U);
}

// What the uid check finds when the tag set and the users agree on `uids`
// (tagd's, then io's): only stage 6's checks can find a change.
std::vector<std::string> changes_when_unchanged(std::uint32_t tagd,
                                                std::uint32_t io_uid) {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = tagd},
                     {.name = "io", .uid = io_uid}};
    const conf::FixedUidLookup lookup(
        std::map<std::string, std::uint32_t, std::less<>>{
            {"scada-tagd", tagd}, {"scada-io", io_uid}});
    const Result<std::vector<std::string>> changed = changed_uids(lookup, set);
    EXPECT_TRUE(changed.ok());
    return changed.ok() ? changed.value() : std::vector<std::string>{};
}

// The C++ review of PR 270: uid 0 and a shared uid count as changed even
// when the user still has the uid the tag set holds, as stage 6 refuses
// both (12.2); dropping either check fails one of these.
TEST(ChangedUids, UidZeroIsAChangeEvenWhenUnchanged) {
    EXPECT_EQ(changes_when_unchanged(TAGD_ID, 0).size(), 1U);
}

TEST(ChangedUids, ASharedUidIsAChangeEvenWhenUnchanged) {
    EXPECT_EQ(changes_when_unchanged(TAGD_ID, TAGD_ID).size(), 1U);
    EXPECT_TRUE(changes_when_unchanged(TAGD_ID, IO_ID).empty());
}

// Step 1: an apply left `started` is observed again and recorded "after
// restart" (13.5); nobody reports, so `incomplete`.
TEST_F(BootObserve, AStartedApplyIsRecordedAfterRestart) {
    {
        const Result<confstore::Store> store =
            confstore::Store::open(this->store());
        ASSERT_TRUE(store.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            store.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        commit_tree(store.value(), lock.value(), context().owner, hash_one(),
                    "unit: {}\n");
    }
    EXPECT_EQ(observe(), BOOT_OK);
    const Result<confstore::Store> store =
        confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    const Result<std::string> text = confstore::read_file_at(
        store.value().descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    ASSERT_TRUE(text.ok());
    const Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(text.value());
    ASSERT_TRUE(record.ok());
    EXPECT_EQ(record.value().state, confstore::ApplyState::INCOMPLETE);
    EXPECT_TRUE(record.value().after_restart);
}

// `--recover` on a store that holds a version commits nothing; a caller
// that is not root opens nothing.
TEST_F(BootObserve, RecoverLeavesAStoreWithAVersion) {
    make_refused();
    EXPECT_EQ(run_recover(context(), log()), BOOT_OK);
    EXPECT_EQ(active(), 2U);
    context().credentials.real_uid = 1;
    EXPECT_EQ(run_recover(context(), log()), BOOT_FAILED);
    EXPECT_EQ(run_observe(context(), log()), BOOT_FAILED);
}

}  // namespace
}  // namespace scada::confctl
