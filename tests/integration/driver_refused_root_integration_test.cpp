// A driver process that cannot map a region of another process (tag
// database 3.3; decision D-271): its `sys.proc.drv-test.regions_refused`
// counts it and it logs `driver-regions-refused`; once the region can be
// mapped the count is 0 again. The refusal is made by permission: the
// driver runs as another user in the database's group, and the requester's
// command queue, which the driver consumes, is made readable by its owner
// alone, so the driver's `open` fails with EACCES. It must run as root to
// start the driver as another user: the CTest label `root` keeps it out of
// the presets that run unprivileged (`sudo ctest --preset root`). The same
// way, a driver started under SCHED_IDLE by a user who may not leave it
// runs and says its threads inherit the policy (#544, D-349).

#include "driver_fixture.h"
#include "requester.h"
#include "tagd_fixture.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <sched.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace scada::test::driver_it;

// The driver's user and the database's group. Neither needs to exist in
// the user database.
constexpr uid_t DRIVER_UID = 65533;
constexpr gid_t DB_GID = 65534;
constexpr mode_t TRAVERSABLE = 0711;
constexpr mode_t RUNNABLE = 0755;
constexpr mode_t OWNER_ONLY = 0600;
constexpr mode_t REGION_MODE = 0640;
constexpr mode_t OWNER_DIRECTORY = 0700;
// `config_state` of a refusal (DI 10).
constexpr std::uint64_t REFUSED = 2;
// Three log periods of the driver (1 s) in its heartbeats (50 ms).
constexpr std::uint64_t SEVERAL_LOG_PERIODS_OF_BEATS = 60;
// How often `heartbeats_pass` looks at the heartbeat.
constexpr std::chrono::milliseconds POLL{10};

class RegionsRefusedAsUser : public DriverProcess {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test starts the driver as another user and must run as "
               "root: sudo ctest --preset root";
        DriverProcess::SetUp();
        ASSERT_FALSE(HasFailure());
        ASSERT_TRUE(share_with_driver()) << "cannot prepare " << base();
        ASSERT_TRUE(copy_commands(base().parent_path() / "bin"))
            << "cannot copy the executables";
    }

    // The file of the queue `name` in generation 1.
    [[nodiscard]] std::filesystem::path queue_file(
        const std::string& name) const {
        return base() / "gen-1" / name;
    }

    struct Running {
        std::unique_ptr<Requester> requester;
        std::filesystem::path queue;  // the request queue, made 0600
        ChildProcess sim;
        ChildProcess driver;
    };

    // The requester attached, its request queue readable by its owner
    // alone, and the driver started as its user, consuming that queue.
    std::optional<Running> run_with_refused_queue() {
        with_requester({.sources = {"cmd"}});
        start_tagd({{.name = "line1", .tags = {"d1.v"}}});
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"});
        const std::filesystem::path queue = queue_file("cmd.test.cmd");
        if (requester == nullptr || ::chmod(queue.c_str(), OWNER_ONLY) != 0) {
            return std::nullopt;
        }
        std::optional<ChildProcess> sim =
            start_sim({"--set", "1", "0", "0", "5"});
        if (!sim.has_value()) {
            return std::nullopt;
        }
        std::optional<ChildProcess> driver = start_driver(
            joined(std::vector<std::string>{"--source", "cmd"},
                   tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
        if (!driver.has_value()) {
            return std::nullopt;
        }
        return Running{.requester = std::move(requester),
                       .queue = queue,
                       .sim = std::move(*sim),
                       .driver = std::move(*driver)};
    }

    // Waits until the driver has written `beats` more heartbeats, as a
    // context of this process sees in its `proc` region; false after
    // WAIT_LIMIT.
    [[nodiscard]] bool heartbeats_pass(std::uint64_t beats) const {
        const std::string base_dir = base().string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{0}};
        scada_ctx* ctx = nullptr;
        std::uint16_t index = 0;
        scada_proc_status_t status{};
        if (scada_tag_observe_opts(&options, &ctx) != SCADA_OK) {
            return false;
        }
        bool passed = false;
        if (scada_proc_resolve(ctx, "drv-test", &index) == SCADA_OK &&
            scada_proc_status(ctx, index, &status) == SCADA_OK) {
            const std::uint64_t until = status.heartbeat + beats;
            const auto deadline = std::chrono::steady_clock::now() + WAIT_LIMIT;
            while (std::chrono::steady_clock::now() < deadline) {
                if (scada_proc_status(ctx, index, &status) == SCADA_OK &&
                    status.heartbeat >= until) {
                    passed = true;
                    break;
                }
                std::this_thread::sleep_for(POLL);
            }
        }
        scada_tag_detach(ctx);
        return passed;
    }

    // The refusal in the tag, and in the record with the queue's name and
    // its writer, the requester `cmd` (scada_region_info, TD 2.7; #357).
    ::testing::AssertionResult counted_and_named(std::uint32_t refused,
                                                 ChildProcess& driver) {
        if (!eventually(refused, at_least_one)) {
            return ::testing::AssertionFailure()
                   << "regions_refused stayed 0: " << driver.err();
        }
        constexpr std::string_view RECORD =
            R"(MESSAGE_ID="driver-regions-refused")";
        if (!logs(driver, RECORD)) {
            return ::testing::AssertionFailure()
                   << "no record: " << driver.err();
        }
        // REGION and PROCESS of the same record, its one line.
        const std::string err = driver.err();
        const std::size_t found = err.find(RECORD);
        const std::size_t newline = err.rfind('\n', found);
        const std::size_t begin =
            newline == std::string::npos ? 0 : newline + 1;
        const std::size_t end = err.find('\n', found);
        const std::string line = err.substr(
            begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!has(line, R"(REGION="cmd.test.cmd")") ||
            !has(line, R"(PROCESS="cmd")")) {
            return ::testing::AssertionFailure()
                   << "the record does not name the queue and its writer: "
                   << line;
        }
        return ::testing::AssertionSuccess();
    }

    // The options of scada-test-as-user before the user, for a fixture
    // that starts the driver in another way.
    [[nodiscard]] virtual std::vector<std::string> as_user_options() const {
        return {};
    }

    static bool at_least_one(const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && value.value >= 1;
    }
    static bool none(const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && value.value == 0;
    }

private:
    // The test's directory traversable, and the base and retain
    // directories in the database's group: scada-tagd (root here) keeps
    // them, and the driver reaches them through their group.
    [[nodiscard]] bool share_with_driver() const {
        const std::filesystem::path top = base().parent_path();
        const std::string retain =
            scada::test::tagd::retain_dir_for(base().string());
        return ::chmod(top.c_str(), TRAVERSABLE) == 0 &&
               ::chown(base().c_str(), 0, DB_GID) == 0 &&
               ::chown(retain.c_str(), 0, DB_GID) == 0;
    }

    // Copies scada-test-as-user and scada-drv-test to `bin`, which the
    // driver's user can reach, and runs the driver through them.
    [[nodiscard]] bool copy_commands(const std::filesystem::path& bin) {
        if (::mkdir(bin.c_str(), RUNNABLE) != 0) {
            return false;
        }
        std::optional<std::vector<std::string>> as_user =
            copies_in(bin, command_from("SCADA_TEST_AS_USER_COMMAND", {}));
        std::optional<std::vector<std::string>> driver =
            copies_in(bin, command_from("SCADA_DRV_TEST_COMMAND", {}));
        if (!as_user.has_value() || !driver.has_value()) {
            return false;
        }
        const std::vector<std::string> options = as_user_options();
        as_user->insert(as_user->end(), options.begin(), options.end());
        run_driver_as(DRIVER_UID, DB_GID, std::move(*as_user),
                      std::move(*driver));
        return true;
    }

    // `command` with each element that is an absolute path to a regular
    // file replaced by a copy in `bin`, mode 0755, which the driver's user
    // can run; nothing if a copy fails.
    static std::optional<std::vector<std::string>> copies_in(
        const std::filesystem::path& bin, std::vector<std::string> command) {
        for (std::string& element : command) {
            const std::filesystem::path original(element);
            std::error_code error;
            if (!original.is_absolute() ||
                !std::filesystem::is_regular_file(original, error)) {
                continue;
            }
            const std::filesystem::path copy = bin / original.filename();
            std::filesystem::copy_file(
                original, copy,
                std::filesystem::copy_options::overwrite_existing, error);
            if (error || ::chmod(copy.c_str(), RUNNABLE) != 0) {
                return std::nullopt;
            }
            element = copy.string();
        }
        return command;
    }
};

// The owner's ruling on #308 (D-271): the refusal is seen in the tag and
// the log, and goes once the region can be mapped.
TEST_F(RegionsRefusedAsUser, ARefusedQueueIsCountedLoggedAndClearsAgain) {
    std::optional<Running> running = run_with_refused_queue();
    if (!running.has_value()) {
        FAIL() << "no simulator, requester or driver";
    }
    ChildProcess& driver = running->driver;
    observe();
    const std::uint32_t refused = handle("sys.proc.drv-test.regions_refused");
    EXPECT_TRUE(counted_and_named(refused, driver));
    // The refusal stays over several looks of the driver's log, once a
    // second: 60 heartbeats of 50 ms. It is logged once, on the rise only.
    ASSERT_TRUE(heartbeats_pass(SEVERAL_LOG_PERIODS_OF_BEATS));

    // Readable by the group again: mapped at the next look, about a second
    // later (TD 8.4), and nothing is refused.
    ASSERT_EQ(::chmod(running->queue.c_str(), REGION_MODE), 0);
    EXPECT_TRUE(eventually(refused, none)) << driver.err();
    EXPECT_TRUE(stops_cleanly(driver));
    EXPECT_EQ(count_of(driver.err(), R"(MESSAGE_ID="driver-regions-refused")"),
              1U)
        << driver.err();
}

// D-320 (#442; the systems review of PR 493): a store the driver's user may
// not open (mode 0700, owned by root: PERMISSION_DENIED) is a deployment
// fault, refused at the start: attached, `config_state` 2 with
// `config_id` 0 and `driver-config-refused` CASE `store_unusable`, the
// errno in REASON. Once the store can be opened, the driver leaves the
// refusal and starts again; this store has no active version, so it idles.
// The root preset is the only one where a permission can be refused: an
// unprivileged run owns its store, and root bypasses permissions.
class StoreUnusableAsUser : public RegionsRefusedAsUser {
protected:
    // The refusal: its record with the errno, and state 2 with
    // `config_id` 0 in the driver's tags.
    ::testing::AssertionResult refused_unusable(ChildProcess& driver) {
        if (!logs(driver, R"(CASE="store_unusable")")) {
            return ::testing::AssertionFailure() << "no refusal";
        }
        if (!has(driver.err(), std::generic_category().message(EACCES))) {
            return ::testing::AssertionFailure()
                   << "no EACCES: " << driver.err();
        }
        observe();
        if (!eventually(handle("sys.proc.drv-test.config_state"), refused)) {
            return ::testing::AssertionFailure()
                   << "not state 2: " << driver.err();
        }
        if (read(handle("sys.proc.drv-test.config_id")).value != 0U) {
            return ::testing::AssertionFailure() << "config_id not 0";
        }
        return ::testing::AssertionSuccess();
    }

    // Started again once the store opens: this store has no active
    // version, so it idles; the refusal was logged once.
    static ::testing::AssertionResult started_again(ChildProcess& driver) {
        if (!logs(driver, R"(MESSAGE_ID="driver-idle-no-version")") ||
            !has(driver.err(), "idle: no active version")) {
            return ::testing::AssertionFailure()
                   << "not idle: " << driver.err();
        }
        if (count_of(driver.err(), R"(MESSAGE_ID="driver-config-refused")") !=
            1U) {
            return ::testing::AssertionFailure()
                   << "refused more than once: " << driver.err();
        }
        return ::testing::AssertionSuccess();
    }

    static bool refused(const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && value.value == REFUSED;
    }
};

TEST_F(StoreUnusableAsUser, AStoreItMayNotOpenIsRefusedUntilItCan) {
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const std::filesystem::path store = base().parent_path() / "store";
    ASSERT_EQ(::mkdir(store.c_str(), OWNER_DIRECTORY), 0);
    ASSERT_EQ(::mkdir((store / "versions").c_str(), RUNNABLE), 0);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store.string(), "--endpoint", "line1", "tcp",
                      "127.0.0.1", "1"});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ChildProcess& process = *driver;
    ASSERT_TRUE(refused_unusable(process));
    // Usable again: at the next look, within the 5 s poll.
    ASSERT_EQ(::chmod(store.c_str(), RUNNABLE), 0);
    EXPECT_TRUE(started_again(process));
    EXPECT_TRUE(stops_cleanly(process));
}

// #544 (D-349): a driver started under SCHED_IDLE by a user who may not
// leave it (RLIMIT_NICE 0, no CAP_SYS_NICE) still runs: its main thread and
// the threads that would be put under the normal scheduler are refused it,
// keep or start with the process's own policy, and the driver says so once,
// for its main thread (#545, D-360). scada-test-as-user sets this up as the
// driver's user (`--idle`), with no privilege.
class IdleDriverAsUser : public RegionsRefusedAsUser {
protected:
    [[nodiscard]] std::vector<std::string> as_user_options() const override {
        return {"--idle"};
    }

    static constexpr std::string_view RECORD =
        R"(MESSAGE_ID="driver-thread-policy-inherited")";

    struct Started {
        ChildProcess sim;
        ChildProcess driver;
    };

    // scada-tagd, the simulator and the driver, started as its user under
    // SCHED_IDLE; nothing if the simulator or the driver did not start.
    std::optional<Started> start_idle_driver() {
        start_tagd({{.name = "line1", .tags = {"d1.v"}}});
        std::optional<ChildProcess> sim =
            start_sim({"--set", "1", "0", "0", "5"});
        if (!sim.has_value()) {
            return std::nullopt;
        }
        std::optional<ChildProcess> driver = start_driver(
            joined(tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
        if (!driver.has_value()) {
            return std::nullopt;
        }
        return Started{.sim = std::move(*sim), .driver = std::move(*driver)};
    }

    static bool good(const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD;
    }

    // It runs: the device's value is read, and the heartbeat goes on over
    // several log periods. Every thread is under SCHED_IDLE, as the record
    // says.
    ::testing::AssertionResult runs_idle(ChildProcess& driver) {
        observe();
        if (!eventually(handle("d1.v"), good)) {
            return ::testing::AssertionFailure()
                   << "the value is not read: " << driver.err();
        }
        if (!heartbeats_pass(SEVERAL_LOG_PERIODS_OF_BEATS)) {
            return ::testing::AssertionFailure() << "no heartbeat";
        }
        return all_idle(driver.pid());
    }

    // Every thread of `pid` under SCHED_IDLE.
    static ::testing::AssertionResult all_idle(int pid) {
        const std::optional<std::vector<int>> policies = thread_policies(pid);
        if (!policies.has_value() || policies->empty()) {
            return ::testing::AssertionFailure() << "no thread policies";
        }
        for (const int policy : *policies) {
            if (policy != SCHED_IDLE) {
                return ::testing::AssertionFailure()
                       << "a thread under policy " << policy;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // The policies of the threads of `pid`, as /proc/<pid>/task/*/stat
    // gives them (field 41, after the parenthesised name); nothing if a
    // thread's cannot be read.
    static std::optional<std::vector<int>> thread_policies(int pid) {
        // Fields 3 to 40 come before it.
        constexpr int FIELDS_BEFORE_POLICY = 38;
        std::vector<int> policies;
        std::error_code error;
        const std::filesystem::path tasks =
            std::filesystem::path("/proc") / std::to_string(pid) / "task";
        for (const auto& task :
             std::filesystem::directory_iterator(tasks, error)) {
            std::ifstream file(task.path() / "stat");
            std::string stat;
            std::getline(file, stat);
            const std::size_t name_end = stat.rfind(')');
            if (name_end == std::string::npos) {
                return std::nullopt;
            }
            std::istringstream fields(stat.substr(name_end + 1));
            std::string field;
            for (int index = 0; index < FIELDS_BEFORE_POLICY; ++index) {
                fields >> field;
            }
            int policy = -1;
            if (!(fields >> policy)) {
                return std::nullopt;
            }
            policies.push_back(policy);
        }
        if (error) {
            return std::nullopt;
        }
        return policies;
    }
};

TEST_F(IdleDriverAsUser, RunsAndSaysOnceThatItsThreadsInheritThePolicy) {
    std::optional<Started> started = start_idle_driver();
    if (!started.has_value()) {
        FAIL() << "no simulator or driver";
    }
    ChildProcess& process = started->driver;
    ASSERT_TRUE(logs(process, RECORD));
    // The main thread, whose main() first asked for the normal scheduler
    // and was refused, takes the process's one record (#545, D-360).
    EXPECT_TRUE(has(process.err(), R"(THREAD="main")")) << process.err();
    EXPECT_FALSE(has(process.err(), R"(THREAD="channel")")) << process.err();
    EXPECT_TRUE(runs_idle(process));
    EXPECT_TRUE(stops_cleanly(process));
    EXPECT_EQ(count_of(process.err(), RECORD), 1U) << process.err();
}

}  // namespace
