// Integration tests for scada-tagd: they start the real executable against
// a tag database in a temporary directory, with a listener standing in for
// systemd and a helper process standing in for another service.
//
// Every wait is on a condition: a message from the service, a line in its
// log, or its exit.

#include "tagd_fixture.h"

#include "scada/common/fd.h"
#include "scada/tag/scada_tag.h"
#include "scada/tagd/tagd.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using scada::test::ChildProcess;
using namespace scada::test::tagd;

// Times of the tag set the tests use, in ms. The heartbeat timeout of the
// process `io` is long against its heartbeat period, so that a busy machine
// does not make it look dead.
constexpr int CHECK_MS = 50;
constexpr int IO_TIMEOUT_MS = 1000;
constexpr int IO_PERIOD_MS = 50;
// The watchdog interval for tests that read the feeds; the service feeds
// four times in one, every 50 ms. All others use QUIET_WATCHDOG.
constexpr std::chrono::milliseconds FAST_WATCHDOG{200};
// Watchdog messages with the short interval that take longer together than
// the heartbeat timeout of `io`: 30 messages, at least 50 ms apart.
constexpr int FEEDS_BEYOND_IO_TIMEOUT = 30;

// Watchdog messages with the short interval, 50 ms apart, in which the
// liveness check and the sweep run several times.
constexpr int FEEDS_OVER_SEVERAL_CHECKS = 4;

// Exit codes of the helper process.
constexpr int PEER_EXIT_FAILED = 1;
constexpr int PEER_EXIT_BUSY = 3;

// Modes of the tag database contract, section 3.1.
constexpr mode_t BASE_DIR_MODE = 02750;
constexpr mode_t GENERATION_DIR_MODE = 03770;
constexpr mode_t REGION_FILE_MODE = 0640;
// The permission bits, the set-id bits and the sticky bit of a mode.
constexpr mode_t MODE_BITS = 07777;
// The mode of the base directory without its set-group-id bit.
constexpr mode_t NOT_SETGID_MODE = 0750;

mode_t mode_of(const std::filesystem::path& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 ? info.st_mode & MODE_BITS : 0;
}

ino_t inode_of(const std::filesystem::path& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0 ? info.st_ino : 0;
}

// The log lines of scada-tagd about the process `io`.
constexpr std::string_view IO_UP = R"(process up PROCESS="io")";
constexpr std::string_view IO_NOT_ATTACHED =
    R"(process not attached PROCESS="io")";
constexpr std::string_view IO_HEARTBEAT_STALE =
    R"(process down PROCESS="io" REASON="heartbeat stale")";
constexpr std::string_view IO_NOT_RUNNING =
    R"(process down PROCESS="io" REASON="not running")";

class TagdService : public ::testing::Test {
protected:
    void SetUp() override {
        // Removed by a cleaner process even if the test binary is killed
        // (decision D-48).
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-tagd-it-");
        if (!temp.has_value()) {
            FAIL() << "no temporary directory";
        }
        temp_.emplace(std::move(*temp));
        root_ = temp_->path();
        base_ = root_ / "base";
        std::filesystem::create_directory(base_);
        // The owner and mode the platform gives /dev/shm/scada.
        ASSERT_EQ(::chmod(base_.c_str(), BASE_DIR_MODE), 0);
        write_tag_set(false);
    }

    void TearDown() override { temp_.reset(); }

    // scada-tagd and a process `io` with one tag, both as the user of the
    // test. With `more_tags` it is another tag set. In name order `io` is
    // process 0.
    void write_tag_set(bool more_tags) const {
        const std::string uid = std::to_string(::geteuid());
        std::ofstream file(tag_set_path());
        file << R"({"format": 1, "heartbeat_check_ms": )" << CHECK_MS
             << R"(, "processes": [{"name": "tagd", "uid": )" << uid
             << R"(}, {"name": "io", "uid": )" << uid
             << R"(, "heartbeat_timeout_ms": )" << IO_TIMEOUT_MS
             << R"(}], "owners": [{"name": "io", "process": "io", )"
             << R"("change_ring_capacity": 1024}], "queues": [], )"
             << R"("tags": [{"name": "plant.level", "owner": "io", )"
             << R"("type": "float64"})";
        if (more_tags) {
            file << R"(, {"name": "plant.flow", "owner": "io", )"
                 << R"("type": "float64"})";
        }
        file << "]}\n";
    }

    [[nodiscard]] std::string tag_set_path() const {
        return (root_ / "tag-set.json").string();
    }

    [[nodiscard]] const std::filesystem::path& base() const { return base_; }

    [[nodiscard]] std::filesystem::path generation_one() const {
        return base_ / "gen-1";
    }

    [[nodiscard]] std::string current_target() const {
        std::error_code error;
        return std::filesystem::read_symlink(base_ / "current", error).string();
    }

    // Starts scada-tagd on the test's tag set and base directory, with the
    // watchdog interval `watchdog`. Nothing, with a failed expectation, if
    // it could not be started.
    [[nodiscard]] std::optional<RunningTagd> start_tagd(
        std::chrono::milliseconds watchdog = QUIET_WATCHDOG) const {
        return scada::test::tagd::start_tagd(tag_set_path(), base_.string(),
                                             watchdog);
    }

    // Starts scada-tagd and waits until it has reported readiness.
    [[nodiscard]] std::optional<RunningTagd> ready_tagd(
        std::chrono::milliseconds watchdog = QUIET_WATCHDOG) const {
        return scada::test::tagd::ready_tagd(tag_set_path(), base_.string(),
                                             watchdog);
    }

    // Starts the helper that attaches as the process `io` through the C
    // interface and writes its heartbeat, with `extra` as further
    // arguments. Nothing, with a failed expectation, if it could not be
    // started.
    [[nodiscard]] std::optional<ChildProcess> start_io(
        const std::vector<std::string>& extra = {}) const {
        std::vector<std::string> arguments{base().string(), "io",
                                           std::to_string(IO_PERIOD_MS)};
        arguments.insert(arguments.end(), extra.begin(), extra.end());
        const std::vector<std::string> command =
            command_from("SCADA_TAG_PEER_COMMAND", arguments);
        if (command.empty()) {
            return std::nullopt;
        }
        std::optional<ChildProcess> helper = ChildProcess::start(command);
        if (!helper.has_value()) {
            ADD_FAILURE() << "could not start the helper process";
        }
        return helper;
    }

    // As `start_io`, and waits until the helper has attached.
    [[nodiscard]] std::optional<ChildProcess> attached_io(
        const std::vector<std::string>& extra = {}) const {
        std::optional<ChildProcess> helper = start_io(extra);
        if (helper.has_value()) {
            EXPECT_TRUE(helper->wait_for_output(attached, WAIT_LIMIT))
                << helper->err();
        }
        return helper;
    }

private:
    std::optional<scada::test::TempDirectory> temp_;
    std::filesystem::path root_;
    std::filesystem::path base_;
};

// A tag set with the owner `tagd`, its tag `tag`, and the process
// `reader`, both of the user of the test (D-304).
void write_foreign_tag_set(const std::filesystem::path& path,
                           std::string_view tag) {
    const std::string uid = std::to_string(::geteuid());
    std::ofstream file(path, std::ios::trunc);
    file << R"({"format": 1, "heartbeat_check_ms": )" << CHECK_MS
         << R"(, "processes": [{"name": "tagd", "uid": )" << uid
         << R"(}, {"name": "reader", "uid": )" << uid
         << R"(}], "owners": [{"name": "tagd", "process": "tagd", )"
         << R"("change_ring_capacity": 1024}], "queues": [], )"
         << R"("tags": [{"name": ")" << tag
         << R"(", "owner": "tagd", "type": "uint64"}]})" << "\n";
}

// Makes gen-9 in `base` as a build of layout version 1 left it: the magic
// of the header of `generation_one`, then version 1, and `proc.io`, whose
// lock the returned descriptor holds. Invalid, with a failed expectation,
// if that fails.
scada::Fd locked_foreign_generation(
    const std::filesystem::path& base,
    const std::filesystem::path& generation_one) {
    constexpr std::size_t MAGIC_BYTES = 8;
    std::array<char, MAGIC_BYTES> magic{};
    {
        std::ifstream header(generation_one / "header", std::ios::binary);
        header.read(magic.data(), magic.size());
        EXPECT_TRUE(header.good());
    }
    const std::filesystem::path foreign = base / "gen-9";
    std::filesystem::create_directory(foreign);
    {
        const std::array<char, 4> version{1, 0, 0, 0};
        std::ofstream header(foreign / "header", std::ios::binary);
        header.write(magic.data(), magic.size());
        header.write(version.data(), version.size());
    }
    const std::filesystem::path proc = foreign / "proc.io";
    std::ofstream(proc).close();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    scada::Fd lock(::open(proc.c_str(), O_RDONLY | O_CLOEXEC));
    EXPECT_TRUE(lock.valid()) << proc;
    EXPECT_EQ(::flock(lock.get(), LOCK_EX | LOCK_NB), 0) << proc;
    return lock;
}

// Waits, at most WAIT_LIMIT, until `handle` reads `wanted` GOOD; each wait
// between reads is for the next change of `sub`'s owner, at most
// NEXT_CHANGE_MS.
bool reads_good(scada_ctx* reader, std::uint32_t handle, scada_sub* sub,
                std::uint64_t wanted) {
    constexpr int NEXT_CHANGE_MS = 50;
    const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
    while (std::chrono::steady_clock::now() < end) {
        scada_value value{};
        if (scada_tag_read(reader, handle, &value) == SCADA_OK &&
            value.quality == SCADA_QUALITY_GOOD && value.value == wanted) {
            return true;
        }
        scada_change change{};
        static_cast<void>(scada_sub_next(sub, &change, NEXT_CHANGE_MS));
    }
    return false;
}

// `reader`'s attachment, the handle of a tag and a subscription to the
// owner `tagd`, closed at the end of a test.
class ForeignTagReader {
public:
    ForeignTagReader() = default;
    ForeignTagReader(const ForeignTagReader&) = delete;
    ForeignTagReader& operator=(const ForeignTagReader&) = delete;
    ForeignTagReader(ForeignTagReader&&) = delete;
    ForeignTagReader& operator=(ForeignTagReader&&) = delete;
    ~ForeignTagReader() {
        scada_sub_close(sub_);
        scada_tag_detach(ctx_);
    }

    // Attaches as `reader` to the tag database at `base`, resolves `tag`
    // and subscribes to `tagd`. False if any of that fails.
    bool open(const std::filesystem::path& base, std::string_view tag) {
        const std::string base_dir = base.string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        return scada_tag_attach_opts("reader", &options, &ctx_) == SCADA_OK &&
               scada_tag_resolve(ctx_, std::string(tag).c_str(), &handle_) ==
                   SCADA_OK &&
               scada_sub_open(ctx_, "tagd", &sub_) == SCADA_OK;
    }

    // Whether the tag reads `wanted` GOOD within WAIT_LIMIT.
    [[nodiscard]] bool reads(std::uint64_t wanted) const {
        return reads_good(ctx_, handle_, sub_, wanted);
    }

private:
    scada_ctx* ctx_ = nullptr;
    std::uint32_t handle_ = SCADA_INVALID_HANDLE;
    scada_sub* sub_ = nullptr;
};

TEST(TagdProcess, HelpPrintsTheUsageAndExitsWithSuccess) {
    const std::vector<std::string> command =
        command_from("SCADA_TAGD_COMMAND", {"--help"});
    ASSERT_FALSE(command.empty());
    std::optional<ChildProcess> child = ChildProcess::start(command);
    if (!child.has_value()) {
        FAIL() << "could not start " << command.front();
    }
    EXPECT_EQ(child->wait_for_exit(WAIT_LIMIT), scada::tagd::EXIT_OK);
    EXPECT_TRUE(child->out().starts_with("Usage: scada-tagd")) << child->out();
    EXPECT_EQ(child->err(), "");
}

TEST_F(TagdService, ReportsReadyOnceTheGenerationExists) {
    std::optional<RunningTagd> tagd = start_tagd();
    if (!tagd.has_value()) {
        return;
    }
    // Ready is the first message, and it comes after the generation is
    // there: other services start on it.
    EXPECT_EQ(tagd->listener.receive(WAIT_LIMIT), "READY=1")
        << tagd->child.err();
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_EQ(mode_of(generation_one()), GENERATION_DIR_MODE);
    EXPECT_EQ(mode_of(generation_one() / "header"), REGION_FILE_MODE);
    EXPECT_EQ(mode_of(generation_one() / "proc.tagd"), REGION_FILE_MODE);
    EXPECT_EQ(tagd->listener.receive(WAIT_LIMIT), "STATUS=Generation 1");
    stop(*tagd);
}

TEST_F(TagdService, FeedsTheWatchdogAndStopsOnSigterm) {
    std::optional<RunningTagd> tagd = ready_tagd(FAST_WATCHDOG);
    if (!tagd.has_value()) {
        return;
    }
    // The watchdog is fed from the loop that checks liveness.
    EXPECT_TRUE(feeds_watchdog(*tagd, 3));
    stop(*tagd);

    EXPECT_EQ(tagd->child.out(), "");
    EXPECT_NE(tagd->child.err().find(R"(generation created GENERATION="1")"),
              std::string::npos)
        << tagd->child.err();
    EXPECT_NE(tagd->child.err().find("stopped on request"), std::string::npos);
    // The generation stays for the other services.
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_TRUE(std::filesystem::exists(generation_one() / "header"));
}

// Conformance test 5, the part of scada-tagd, with real processes: an owner
// killed with SIGKILL is reported down once its heartbeat is older than its
// timeout.
TEST_F(TagdService, Conformance05KilledProcessIsMarkedDown) {
    std::optional<RunningTagd> tagd = ready_tagd();
    if (!tagd.has_value()) {
        return;
    }
    std::optional<ChildProcess> helper = attached_io();
    if (!helper.has_value()) {
        return;
    }
    EXPECT_TRUE(logs(*tagd, IO_UP));

    const std::size_t mark = tagd->child.err().size();
    kill(*helper);
    EXPECT_TRUE(logs(*tagd, IO_HEARTBEAT_STALE, mark));
    stop(*tagd);
}

// Conformance test 5, continued: the process is restarted, reuses its
// region and is reported up again.
TEST_F(TagdService, Conformance05RestartedProcessIsMarkedUpAgain) {
    std::optional<RunningTagd> tagd = ready_tagd();
    std::optional<ChildProcess> helper = attached_io();
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    kill(*helper);
    EXPECT_TRUE(logs(*tagd, IO_HEARTBEAT_STALE));

    const std::size_t mark = tagd->child.err().size();
    const std::optional<ChildProcess> again = attached_io();
    EXPECT_TRUE(logs(*tagd, IO_UP, mark));
    stop(*tagd);
}

// Conformance test 6, the part of scada-tagd: a process that stops cleanly
// is reported down as not running, without waiting for its timeout.
TEST_F(TagdService, Conformance06CleanlyStoppedProcessIsMarkedDown) {
    std::optional<RunningTagd> tagd = ready_tagd();
    std::optional<ChildProcess> helper = attached_io();
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(logs(*tagd, IO_UP));

    EXPECT_TRUE(stops_cleanly(*helper));
    EXPECT_TRUE(logs(*tagd, IO_NOT_RUNNING));
    stop(*tagd);
}

// Issue #60: a process that has not attached to a new generation leaves a
// trace in the log of the first check. Its flag is unchanged by that, so
// attaching later is still logged as `process up`.
TEST_F(TagdService, AProcessNotAttachedAtTheFirstCheckIsLogged) {
    std::optional<RunningTagd> tagd = ready_tagd();
    if (!tagd.has_value()) {
        return;
    }
    EXPECT_TRUE(logs(*tagd, IO_NOT_ATTACHED));

    const std::size_t mark = tagd->child.err().size();
    const std::optional<ChildProcess> helper = attached_io();
    EXPECT_TRUE(logs(*tagd, IO_UP, mark));
    stop(*tagd);
}

// Conformance test 20: restarting scada-tagd with an unchanged tag set
// reuses the generation and replaces no file in it.
TEST_F(TagdService, Conformance20RestartWithTheSameTagSetReusesTheGeneration) {
    std::optional<RunningTagd> first = ready_tagd();
    const std::optional<ChildProcess> helper = attached_io();
    if (!first.has_value() || !helper.has_value()) {
        return;
    }
    const ino_t header = inode_of(generation_one() / "header");
    const ino_t region = inode_of(generation_one() / "proc.io");
    stop(*first);

    std::optional<RunningTagd> second = ready_tagd();
    if (!second.has_value()) {
        return;
    }
    EXPECT_TRUE(logs(*second, R"(generation reused GENERATION="1")"));
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_EQ(inode_of(generation_one() / "header"), header);
    EXPECT_EQ(inode_of(generation_one() / "proc.io"), region);
    stop(*second);
}

// Conformance test 20, continued: the other processes keep running without
// interruption.
TEST_F(TagdService, Conformance20RestartLeavesTheOtherProcessRunning) {
    std::optional<RunningTagd> first = ready_tagd();
    std::optional<ChildProcess> helper = attached_io();
    if (!first.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(logs(*first, IO_UP));
    stop(*first);

    std::optional<RunningTagd> second = ready_tagd(FAST_WATCHDOG);
    if (!second.has_value()) {
        return;
    }
    // The liveness check runs for longer than the heartbeat timeout of
    // `io`: had the restart disturbed the process or its region, it would
    // be reported down in that time.
    EXPECT_TRUE(feeds_watchdog(*second, FEEDS_BEYOND_IO_TIMEOUT));
    stop(*second);
    EXPECT_EQ(second->child.err().find("process down"), std::string::npos)
        << second->child.err();
    // The helper never stopped: it still answers a stop request.
    EXPECT_TRUE(stops_cleanly(*helper));
}

// Issue #42, point 4 (D-36): a process whose heartbeat comes later than its
// timeout records it, and scada-tagd logs it, so that the moment readers
// saw the process down can be traced.
TEST_F(TagdService, ALateHeartbeatIsLogged) {
    std::optional<RunningTagd> tagd = ready_tagd();
    // Half a timeout beyond the timeout of `io`.
    std::optional<ChildProcess> helper = attached_io(
        {"late=" + std::to_string(IO_TIMEOUT_MS + (IO_TIMEOUT_MS / 2))});
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(prints(*helper, "late\n"));
    // Either record: on a loaded machine scada-tagd may first map the region
    // after the late heartbeat (a baseline), or see two late heartbeats in
    // one check.
    EXPECT_TRUE(logs(*tagd, R"(PROCESS="io" LATE_BEATS=")"));
}

// Attach with real processes (issue P1-05): the process creates its own
// regions with the modes of the contract, and the sweep of scada-tagd, which
// runs every 50 ms, leaves them alone.
TEST_F(TagdService, AnAttachedProcessCreatesItsRegionsAndTheyStay) {
    std::optional<RunningTagd> tagd = ready_tagd(FAST_WATCHDOG);
    std::optional<ChildProcess> helper = attached_io();
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(prints(*helper, "regions created=3 reused=0 repaired=0\n"));
    EXPECT_TRUE(logs(*tagd, IO_UP));
    // Several liveness checks and sweeps later the regions are still there.
    EXPECT_TRUE(feeds_watchdog(*tagd, FEEDS_OVER_SEVERAL_CHECKS));
    const std::vector<mode_t> modes{mode_of(generation_one() / "proc.io"),
                                    mode_of(generation_one() / "tags.io"),
                                    mode_of(generation_one() / "changes.io")};
    EXPECT_EQ(modes, std::vector<mode_t>(3, REGION_FILE_MODE));
    EXPECT_EQ(tagd->child.err().find("removed"), std::string::npos)
        << tagd->child.err();
    stop(*tagd);
}

// Conformance test 7 with real processes: an owner killed with SIGKILL in
// the middle of a write repairs its region when it is restarted, and reuses
// every region it had.
TEST_F(TagdService, Conformance07AKilledOwnerRepairsItsRegionOnRestart) {
    std::optional<RunningTagd> tagd = ready_tagd();
    std::optional<ChildProcess> helper = attached_io({"mid-write"});
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(prints(*helper, "mid-write\n"));
    kill(*helper);
    EXPECT_TRUE(logs(*tagd, IO_HEARTBEAT_STALE));

    const std::size_t mark = tagd->child.err().size();
    std::optional<ChildProcess> again = attached_io();
    if (!again.has_value()) {
        return;
    }
    EXPECT_TRUE(prints(*again, "regions created=0 reused=3 repaired=1\n"));
    EXPECT_TRUE(logs(*tagd, IO_UP, mark));
    EXPECT_TRUE(stops_cleanly(*again));
    stop(*tagd);
}

// Conformance test 7, continued: a restart after a clean stop finds nothing
// to repair.
TEST_F(TagdService, Conformance07ARestartAfterACleanStopRepairsNothing) {
    std::optional<RunningTagd> tagd = ready_tagd();
    std::optional<ChildProcess> helper = attached_io();
    if (!tagd.has_value() || !helper.has_value()) {
        return;
    }
    EXPECT_TRUE(stops_cleanly(*helper));
    std::optional<ChildProcess> again = attached_io();
    if (!again.has_value()) {
        return;
    }
    EXPECT_TRUE(prints(*again, "regions created=0 reused=3 repaired=0\n"));
    stop(*tagd);
}

// Conformance test 10, second part, with real processes: a second process
// of the same name is refused and does not disturb the first.
TEST_F(TagdService, Conformance10ASecondProcessOfTheSameNameIsRefused) {
    std::optional<RunningTagd> tagd = ready_tagd();
    std::optional<ChildProcess> first = attached_io();
    std::optional<ChildProcess> second = start_io();
    if (!tagd.has_value() || !first.has_value() || !second.has_value()) {
        return;
    }
    EXPECT_EQ(second->wait_for_exit(WAIT_LIMIT), PEER_EXIT_BUSY)
        << second->err();
    EXPECT_TRUE(logs(*tagd, IO_UP));
    EXPECT_TRUE(stops_cleanly(*first));
    stop(*tagd);
}

// A process cannot attach before scada-tagd has published a generation.
TEST_F(TagdService, WithoutAGenerationAProcessCannotAttach) {
    std::optional<ChildProcess> helper = start_io();
    if (!helper.has_value()) {
        return;
    }
    EXPECT_EQ(helper->wait_for_exit(WAIT_LIMIT), PEER_EXIT_FAILED)
        << helper->err();
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

TEST_F(TagdService, ChangedTagSetCreatesTheNextGeneration) {
    std::optional<RunningTagd> first = ready_tagd();
    if (!first.has_value()) {
        return;
    }
    stop(*first);

    write_tag_set(true);
    std::optional<RunningTagd> second = ready_tagd();
    if (!second.has_value()) {
        return;
    }
    EXPECT_EQ(current_target(), "gen-2");
    EXPECT_TRUE(logs(*second, R"(generation created GENERATION="2")"));
    EXPECT_TRUE(logs(*second, "gen-1 is set to RETIRING"));
    stop(*second);
}

TEST_F(TagdService, SecondInstanceIsRefused) {
    std::optional<RunningTagd> first = ready_tagd();
    std::optional<RunningTagd> second = start_tagd();
    if (!first.has_value() || !second.has_value()) {
        return;
    }
    EXPECT_EQ(second->child.wait_for_exit(WAIT_LIMIT), scada::tagd::EXIT_ERROR);
    EXPECT_NE(
        second->child.err().find("another scada-tagd uses the base directory"),
        std::string::npos)
        << second->child.err();
    // It never reported ready.
    EXPECT_EQ(second->listener.receive(std::chrono::milliseconds(0)),
              std::nullopt);
    stop(*first);
}

TEST_F(TagdService, BaseDirectoryWithTheWrongModeIsRefused) {
    ASSERT_EQ(::chmod(base().c_str(), NOT_SETGID_MODE), 0);
    std::optional<RunningTagd> tagd = start_tagd();
    if (!tagd.has_value()) {
        return;
    }
    EXPECT_EQ(tagd->child.wait_for_exit(WAIT_LIMIT), scada::tagd::EXIT_ERROR);
    EXPECT_NE(tagd->child.err().find("the base directory has the wrong mode"),
              std::string::npos)
        << tagd->child.err();
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

// Decision D-59, point 3: an unusable retain directory has a record and a
// MESSAGE_ID of its own.
TEST_F(TagdService, ARetainDirectoryWithTheWrongModeIsRefusedWithItsRecord) {
    constexpr mode_t WRITABLE_BY_GROUP = 02770;
    const std::string retain = retain_dir_for(base().string());
    ASSERT_EQ(::chmod(retain.c_str(), WRITABLE_BY_GROUP), 0);
    std::optional<RunningTagd> tagd = start_tagd();
    if (!tagd.has_value()) {
        return;
    }
    EXPECT_EQ(tagd->child.wait_for_exit(WAIT_LIMIT), scada::tagd::EXIT_ERROR);
    EXPECT_NE(tagd->child.err().find("the retain directory is not usable"),
              std::string::npos)
        << tagd->child.err();
    EXPECT_NE(tagd->child.err().find("8df1e064b8464d59ad5fa42e9a3070e4"),
              std::string::npos)
        << tagd->child.err();
}

// #234, D-304: `sys.proc.tagd.foreign_layout_processes` counts a process
// that holds the lock of its `proc` region in a generation whose header
// has another layout version, and falls back to 0 once the lock goes. The
// kept generation itself, which needs the timeout of 30 s, is tested in
// libscada-tag with its clock given.
TEST_F(TagdService, TheForeignLayoutTagCountsALockedProcess) {
    constexpr std::string_view TAG = "sys.proc.tagd.foreign_layout_processes";
    write_foreign_tag_set(tag_set_path(), TAG);
    std::optional<RunningTagd> tagd = ready_tagd();
    if (!tagd.has_value()) {
        return;
    }
    std::optional<scada::Fd> lock(
        locked_foreign_generation(base(), generation_one()));
    ASSERT_TRUE(lock->valid());
    ForeignTagReader reader;
    ASSERT_TRUE(reader.open(base(), TAG));
    EXPECT_TRUE(reader.reads(1));
    EXPECT_TRUE(logs(*tagd,
                     "process attached to a generation of another "
                     "layout version"));
    lock.reset();
    EXPECT_TRUE(reader.reads(0));
}

}  // namespace
