// The entry of the config commands (decision D-208): C-1 before anything is
// opened, the lock times the help text gives, and the one assignment of
// `allow_test_build` (D-203).

#include "confctl_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/locks.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_a;
namespace fs = std::filesystem;

// The descriptors this process has open.
std::size_t open_descriptors() {
    std::size_t count = 0;
    for ([[maybe_unused]] const fs::directory_entry& entry :
         fs::directory_iterator("/proc/self/fd")) {
        ++count;
    }
    return count;
}

class Commands : public ConfctlFixture {
protected:
    // `command` with `credentials`: exits 2 with nothing opened, the
    // message of C-1 and nothing written.
    void expect_refused(const Credentials& credentials, ConfigCommand command) {
        context().credentials = credentials;
        std::ostringstream out;
        std::ostringstream err;
        const std::size_t before = open_descriptors();
        EXPECT_EQ(run_config(ConfigRequest{.command = command,
                                           .source = source().string(),
                                           .json = false,
                                           .confirm = false,
                                           .comment = {},
                                           .version = {},
                                           .limit = {},
                                           .old_version = {},
                                           .new_version = {},
                                           .files_only = false},
                             context(), out, err),
                  EXIT_REFUSED);
        EXPECT_EQ(open_descriptors(), before);
        EXPECT_EQ(err.str(),
                  "scadactl: scadactl config must run as root, not "
                  "set-user-id\n");
        EXPECT_TRUE(out.str().empty());
        EXPECT_FALSE(fs::exists(store()));
    }
};

// A caller that is not root, or a set-user-id start, is refused by every
// config command before anything is opened: no store, no lock, no tree.
TEST_F(Commands, ACallerThatIsNotRootOpensNothing) {
    write_source(tree_a());
    fs::remove(store());
    for (const Credentials refused :
         {Credentials{.real_uid = 1000, .effective_uid = 1000, .secure = false},
          Credentials{.real_uid = 1000, .effective_uid = 0, .secure = false},
          Credentials{.real_uid = 0, .effective_uid = 0, .secure = true}}) {
        expect_refused(refused, ConfigCommand::STAGE);
        expect_refused(refused, ConfigCommand::VALIDATE);
        expect_refused(refused, ConfigCommand::COMMIT);
        expect_refused(refused, ConfigCommand::ROLLBACK);
        expect_refused(refused, ConfigCommand::HISTORY);
        expect_refused(refused, ConfigCommand::DIFF);
    }
}

TEST_F(Commands, NothingStagedIsNotValidated) {
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_EQ(err.str(),
              "scadactl: nothing is staged: run scadactl config stage first\n");
}

// With --json, a command that failed says so: exit 1 then is not a refused
// tree.
TEST_F(Commands, JsonTellsAFailureFromARefusal) {
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = true,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_EQ(out.str(),
              "{\"command\":\"validate\",\"outcome\":\"failed\",\"error\":"
              "\"nothing is staged: run scadactl config stage first\"}\n");
}

// When recovery finishes a commit that an earlier command left without its
// result, the operator is told (the review of PR 255).
TEST_F(Commands, ACommitRecordedNotAppliedIsReported) {
    fs::create_directory(store() / "versions");
    {
        const Result<confstore::Store> opened = confstore::Store::open(store());
        ASSERT_TRUE(opened.ok());
        const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
            opened.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(lock.ok());
        confstore::StartedEntry started;
        started.version = 1;
        started.author = {.uid = 0, .name = "root"};
        started.time_ms = test_support::NOW_MS;
        started.comment = "left by a killed command";
        ASSERT_TRUE(confcommit::append_history(opened.value(), lock.value(),
                                               started, context().owner)
                        .ok());
    }
    std::ostringstream out;
    std::ostringstream err;
    static_cast<void>(
        run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                 .source = {},
                                 .json = false,
                                 .confirm = false,
                                 .comment = {},
                                 .version = {},
                                 .limit = {},
                                 .old_version = {},
                                 .new_version = {},
                                 .files_only = false},
                   context(), out, err));
    EXPECT_NE(err.str().find("recovery recorded version 1 as not applied"),
              std::string::npos)
        << err.str();
}

// Another command holds the store: the message names it.
TEST_F(Commands, ABusyStoreNamesItsHolder) {
    Result<confstore::Store> store = confstore::Store::open(this->store());
    ASSERT_TRUE(store.ok());
    const Result<confstore::StoreLock> held = confstore::StoreLock::acquire(
        store.value(), "scadactl config commit", std::chrono::milliseconds(0));
    ASSERT_TRUE(held.ok());
    write_source(tree_a());
    std::ostringstream out;
    std::ostringstream err;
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
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("in use by scadactl config commit (pid "),
              std::string::npos)
        << err.str();
}

// The host lock is taken only under the lock of the same store: another
// store's lock is refused before the host lock is touched (D-208).
TEST_F(Commands, TheHostLockNeedsThisStoresLock) {
    const fs::path other = store().parent_path() / "other";
    fs::create_directory(other);
    const Result<confstore::Store> mine = confstore::Store::open(store());
    const Result<confstore::Store> theirs = confstore::Store::open(other);
    ASSERT_TRUE(mine.ok());
    ASSERT_TRUE(theirs.ok());
    // This store's lock file exists, so the refusal comes from comparing
    // device and inode, not from a missing file.
    {
        const Result<confstore::StoreLock> once = confstore::StoreLock::acquire(
            mine.value(), "test", std::chrono::milliseconds(0));
        ASSERT_TRUE(once.ok());
    }
    ASSERT_TRUE(fs::exists(store() / "lock"));
    const Result<confstore::StoreLock> their_lock =
        confstore::StoreLock::acquire(theirs.value(), "test",
                                      std::chrono::milliseconds(0));
    ASSERT_TRUE(their_lock.ok());
    const Result<confchild::HostLock> refused =
        take_host_lock_under(mine.value(), their_lock.value(),
                             context().host_lock, std::chrono::milliseconds(0));
    EXPECT_EQ(refused.status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_FALSE(fs::exists(context().host_lock));
    const Result<confstore::StoreLock> my_lock = confstore::StoreLock::acquire(
        mine.value(), "test", std::chrono::milliseconds(0));
    ASSERT_TRUE(my_lock.ok());
    const Result<confchild::HostLock> taken =
        take_host_lock_under(mine.value(), my_lock.value(), context().host_lock,
                             std::chrono::milliseconds(0));
    EXPECT_TRUE(taken.ok()) << taken.status().message();
}

// Recovery runs first in every command (13.4): what a killed command left is
// finished even when the command then has nothing to do.
TEST_F(Commands, EveryCommandRecoversFirst) {
    std::ofstream(store() / "apply.json.tmp") << "left";
    fs::create_directories(store() / "staging.tmp" / "tags");
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_FALSE(fs::exists(store() / "apply.json.tmp"));
    EXPECT_FALSE(fs::exists(store() / "staging.tmp"));
}

// The tree an earlier command committed before it was killed.
confcommit::TreeFile left_file() {
    return {"system.yaml", "unit: {}\n"};
}

// The value of `sys.proc.<p>.config_id` for that tree's `config_id`.
std::uint64_t left_tag() {
    return confcommit::config_id_tag(confcommit::config_id_of({left_file()}))
        .value_or(0);
}

// A commit an earlier command made before it was killed: its apply stays
// `started`, the lock free. A first version runs in no generation yet, so
// its apply is a restart, as `kind_of` decides it in a real commit.
void commit_left_started(
    const fs::path& store, const confcommit::StoreOwner& owner,
    confstore::ApplyKind kind = confstore::ApplyKind::RESTART) {
    const Result<confstore::Store> opened = confstore::Store::open(store);
    ASSERT_TRUE(opened.ok());
    const Result<confstore::StoreLock> held = confstore::StoreLock::acquire(
        opened.value(), "killed", std::chrono::milliseconds(0));
    ASSERT_TRUE(held.ok());
    confcommit::CommitRequest request;
    request.tree = {left_file()};
    request.tag_set = "{}";
    request.tag_set_names = "{}";
    request.author = {0, "root"};
    request.time_ms = test_support::NOW_MS;
    request.comment = "left by a killed command";
    request.config_id = confcommit::config_id_of(request.tree);
    request.config_hash = std::string(confstore::DIGEST_TEXT_BYTES, 'f');
    request.expanded_format = "1";
    request.kind = kind;
    ASSERT_TRUE(
        confcommit::commit(opened.value(), held.value(), request, owner).ok());
}

// The state `apply.json` records.
confstore::ApplyState apply_state(const fs::path& store) {
    const Result<confstore::Store> opened = confstore::Store::open(store);
    EXPECT_TRUE(opened.ok());
    if (!opened.ok()) {
        return confstore::ApplyState::STARTED;
    }
    const Result<std::string> apply = confstore::read_file_at(
        opened.value().descriptor(), "apply.json", confstore::MAX_APPLY_BYTES);
    const Result<confstore::ApplyRecord> record =
        apply.ok() ? confstore::read_apply_record(apply.value())
                   : Result<confstore::ApplyRecord>(apply.status());
    EXPECT_TRUE(record.ok());
    return record.ok() ? record.value().state : confstore::ApplyState::STARTED;
}

// The disposition of `signal` (SIGINT unless given) now.
struct sigaction interrupt_disposition(int signal = SIGINT) {
    struct sigaction now {};
    EXPECT_EQ(::sigaction(signal, nullptr, &now), 0);
    return now;
}

// After a command: the disposition of `signal` is what it was before, and
// the store lock is free.
void expect_released(const fs::path& store, const struct sigaction& before,
                     int signal = SIGINT) {
    EXPECT_EQ(interrupt_disposition(signal).sa_handler, before.sa_handler);
    const Result<confstore::Store> opened = confstore::Store::open(store);
    ASSERT_TRUE(opened.ok());
    EXPECT_TRUE(confstore::StoreLock::acquire(opened.value(), "next",
                                              std::chrono::milliseconds(0))
                    .ok());
}

// An apply an earlier command left `started` (its holder killed) is
// observed again at the next command's start and recorded, before the
// command's own work (13.4); the operator is told.
TEST_F(Commands, AnEarlierApplyIsFinishedFirst) {
    // A reload: a report counts without a new generation (G5 is for a
    // restart).
    commit_left_started(store(), context().owner, confstore::ApplyKind::RELOAD);
    reports().report("tagd", left_tag(), confcommit::STATE_APPLIED);
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("the apply of version 1, which an earlier "
                             "command left unfinished, was observed again: "
                             "applied"),
              std::string::npos)
        << err.str();
    EXPECT_EQ(apply_state(store()), confstore::ApplyState::APPLIED);
}

// An earlier apply still unreported after its 30 s is `incomplete`, and
// the operator is told plainly what that means (the review of PR 258).
TEST_F(Commands, AnIncompleteEarlierApplyIsToldPlainly) {
    commit_left_started(store(), context().owner);
    std::ostringstream out;
    std::ostringstream err;
    static_cast<void>(
        run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                 .source = {},
                                 .json = false,
                                 .confirm = false,
                                 .comment = {},
                                 .version = {},
                                 .limit = {},
                                 .old_version = {},
                                 .new_version = {},
                                 .files_only = false},
                   context(), out, err));
    EXPECT_NE(err.str().find("active as version 1; not every running service "
                             "reported it applied within 30 s"),
              std::string::npos)
        << err.str();
    EXPECT_EQ(apply_state(store()), confstore::ApplyState::INCOMPLETE);
}

// A Ctrl-C during that observation records `incomplete` at once and stops
// the command, its locks released; SIGINT's disposition is restored after
// (the review of PR 258, S1).
// A handler the test installs before the command, so that what the guard
// restores is known whatever ran before (the review of PR 258, S3).
void known_handler(int /*signal*/) {}

// Installs `known_handler` for `signal` (SIGINT unless given); the
// disposition before comes back when it goes.
class KnownHandler {
public:
    explicit KnownHandler(int signal = SIGINT) : signal_(signal) {
        struct sigaction mine {};
        mine.sa_handler = known_handler;
        ::sigemptyset(&mine.sa_mask);
        EXPECT_EQ(::sigaction(signal_, &mine, &saved_), 0);
    }
    ~KnownHandler() {
        static_cast<void>(::sigaction(signal_, &saved_, nullptr));
    }
    KnownHandler(const KnownHandler&) = delete;
    KnownHandler& operator=(const KnownHandler&) = delete;
    KnownHandler(KnownHandler&&) = delete;
    KnownHandler& operator=(KnownHandler&&) = delete;

private:
    int signal_;
    struct sigaction saved_ {};
};

TEST_F(Commands, AnInterruptRecordsIncompleteAndStops) {
    commit_left_started(store(), context().owner);
    const KnownHandler known;
    const struct sigaction before = interrupt_disposition();
    ASSERT_EQ(before.sa_handler, &known_handler);
    observer_clock().on_wait([] { static_cast<void>(::raise(SIGINT)); });
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("interrupted"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("nothing is staged"), std::string::npos)
        << err.str();
    EXPECT_EQ(apply_state(store()), confstore::ApplyState::INCOMPLETE);
    expect_released(store(), before);
}

// The terminal hanging up (an ssh connection that drops) during the
// observation is an interruption too: `incomplete`, the locks released,
// SIGHUP's disposition restored (the review of PR 262).
TEST_F(Commands, AHangUpRecordsIncompleteAndStops) {
    commit_left_started(store(), context().owner);
    const KnownHandler known(SIGHUP);
    const struct sigaction before = interrupt_disposition(SIGHUP);
    ASSERT_EQ(before.sa_handler, &known_handler);
    observer_clock().on_wait([] { static_cast<void>(::raise(SIGHUP)); });
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("interrupted"), std::string::npos) << err.str();
    EXPECT_EQ(apply_state(store()), confstore::ApplyState::INCOMPLETE);
    expect_released(store(), before, SIGHUP);
}

// No source of reports given: refused, not skipped.
TEST_F(Commands, ACommandNeedsASourceOfReports) {
    context().reports = nullptr;
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false,
                                       .confirm = false,
                                       .comment = {},
                                       .version = {},
                                       .limit = {},
                                       .old_version = {},
                                       .new_version = {},
                                       .files_only = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("no source of the apply's reports"),
              std::string::npos)
        << err.str();
}

// The help text's times come from the limits of the build.
TEST(LockTimes, TheyAreTheLimitsOfTheBuild) {
    const LockTimes times = lock_times();
    EXPECT_EQ(times.store_lock_wait, 60U);
    EXPECT_EQ(times.validation_child_wall, 640U);
    // io and drv-modbus, 30 s each.
    EXPECT_EQ(times.checks, 60U);
    EXPECT_EQ(times.earlier_observation, 30U);
    EXPECT_EQ(times.validate_host_hold, 700U);
    EXPECT_EQ(times.validate_hold, 730U);
    EXPECT_EQ(times.prompt, 300U);
    EXPECT_EQ(times.observation, 30U);
    EXPECT_EQ(times.commit_hold, 1360U);
}

// The help text says those times and the rules of the commands.
TEST(LockTimes, TheHelpTextSaysThem) {
    const std::string help = config_help();
    for (const std::string_view said :
         {"observing it again for up to 30 s",
          "for up to 640 s (the validation child's",
          "and 60 s (each protocol's check), 700 s in all",
          "holds the store lock for up to 730 s",
          "waits at most 60 s for the store lock,\nthen fails, naming",
          "A full disk refuses",
          "root only",
          "never set-user-id",
          "the author of a change is the\nreal uid",
          "commit and rollback hold the store lock for up to 1360 s",
          "300 s\nfor each of their two questions and 30 s",
          "name yourself",
          "--json needs --confirm and --comment",
          "3 committed and active but not applied by every running service",
          "A commit that keeps the tag set is a reload",
          "A commit that changes the tag set is a\ngeneration change",
          "each output it removes, with its",
          "(SIGHUP) before the commit commits",
          "Ctrl-Z at a question stops the command",
          "also when its apply could not be observed",
          "config rollback [<version>] [--confirm] [--comment <text>]",
          "restores the version that was active\n",
          ("after a\n                       switch back at boot, the "
           "version that ran\n                       before it."),
          ("a version no longer in the\n                       store, the "
           "active version, and one that\n                       holds the "
           "active configuration (the same\n                       "
           "config_id)."),
          ("if scada-tagd refused it at boot, when\n                       and "
           "why."),
          ("Once the history has rotated\n                       that change "
           "out, it restores the active\n                       version's "
           "parent "
           "as its commit recorded\n                       it, and says which "
           "it "
           "used."),
          "--json needs --confirm and --comment.\n  config history",
          "config history [--limit <n>]",
          "config diff [<old> <new>] [--files]",
          "the raw trees, not the\n                       expanded files",
          ("2 for a version not\n                       in the store or "
           "nothing staged"),
          "It writes nothing.",
          "commit and rollback also not confirmed, no comment",
          "for rollback also a version that\ncannot be restored"}) {
        EXPECT_NE(help.find(said), std::string::npos) << said;
    }
}

// D-203: the children run as the caller only where the context allows it,
// assigned once into both setups; the unit's is the build's constant,
// false, whatever the environment says.
TEST(TestBuild, ItIsAssignedOnceFromTheContext) {
    static_assert(!ALLOW_TEST_BUILD);
    const confchild::HostLock held;
    Context context;
    EXPECT_FALSE(context.allow_test_build);
    Setups made = setups(context, held);
    EXPECT_FALSE(made.child.allow_test_build);
    EXPECT_FALSE(made.checks.allow_test_build);
    context.allow_test_build = true;
    made = setups(context, held);
    EXPECT_TRUE(made.child.allow_test_build);
    EXPECT_TRUE(made.checks.allow_test_build);
    EXPECT_EQ(made.child.held_lock, &held);
    EXPECT_EQ(made.checks.held_lock, &held);
}

}  // namespace
}  // namespace scada::confctl
