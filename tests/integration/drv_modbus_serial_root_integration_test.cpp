// The Modbus driver on a serial port it runs as another user for (#106,
// slice r-3c; D-288): the simulator's `--pty-owner` gives its
// pseudo-terminal to that user, who can then open it, and only then; the
// driver run as that user reads over it, and without it logs its failed
// open with the reason that names the install option SCADA_SERIAL_GROUP
// (the owner's ruling (b) on #106). It must run as root to start the
// driver and an open as another user: the CTest label `root` keeps it out
// of the presets that run unprivileged (`sudo ctest --preset root`).

#include "driver_fixture.h"
#include "drv_modbus_fixture.h"
#include "tagd_fixture.h"

#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

// The driver's user and the database's group, as in the other root tests
// (scada-check-user lock). Neither needs to exist in the user database.
constexpr uid_t DRIVER_UID = 65533;
constexpr gid_t DB_GID = 65534;
constexpr mode_t TRAVERSABLE = 0711;
constexpr mode_t RUNNABLE = 0755;
// What a child that opened the pty as DRIVER_UID exits with.
constexpr int OPENED = 0;
constexpr int REFUSED = 1;
constexpr int OTHER = 2;

// The reason of 11.3's `connect failed` record for a port the driver may
// not open (CloseReason::NO_ACCESS).
constexpr std::string_view NO_ACCESS =
    R"x(REASON="no access (install option SCADA_SERIAL_GROUP)")x";

// A reconnect back-off from 100 ms, doubling up to 400 ms: several
// back-offs within a test.
constexpr std::string_view QUICK_RECONNECT =
    ", reconnect: { min: 100ms, max: 400ms }";
constexpr std::int64_t LEAST_BACKOFF_MS = 100;

// The failed opens of c1 the driver's log `err` holds: the sum of the
// COUNT of its `driver-connection-refused` records.
std::uint64_t failed_opens(std::string_view err) {
    constexpr std::string_view RECORD =
        R"(MESSAGE_ID="driver-connection-refused" CHANNEL="c1" )";
    constexpr std::string_view COUNT = R"(COUNT=")";
    std::uint64_t opens = 0;
    for (std::size_t at = err.find(RECORD); at != std::string_view::npos;
         at = err.find(RECORD, at + RECORD.size())) {
        const std::size_t end = err.find('\n', at);
        const std::size_t count = err.find(COUNT, at);
        if (count == std::string_view::npos || count > end) {
            continue;
        }
        opens += std::stoull(std::string(err.substr(count + COUNT.size())));
    }
    return opens;
}

class ModbusSerialAsUser : public ModbusProcess {
protected:
    ModbusSerialAsUser() { use_rtu(); }

    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test starts the driver as another user and must run as "
               "root: sudo ctest --preset root";
        ModbusProcess::SetUp();
        ASSERT_FALSE(HasFailure());
        ASSERT_TRUE(share_with_driver()) << "cannot prepare " << base();
        ASSERT_TRUE(copy_commands(temp_dir() / "bin"))
            << "cannot copy the executables";
    }

    // The pty `path` opened as DRIVER_UID in DB_GID alone, as the driver
    // opens a port: OPENED, REFUSED (EACCES) or OTHER. The child calls
    // only async-signal-safe functions between fork and _exit.
    static int opens_as_driver(const std::string& path) {
        const pid_t child = ::fork();
        if (child == 0) {
            const gid_t group = DB_GID;
            if (::setgroups(1, &group) != 0 || ::setgid(DB_GID) != 0 ||
                ::setuid(DRIVER_UID) != 0) {
                ::_exit(OTHER);
            }
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
            const int file = ::open(path.c_str(),
                                    O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            if (file >= 0) {
                ::_exit(OPENED);
            }
            ::_exit(errno == EACCES ? REFUSED : OTHER);
        }
        int status = 0;
        if (child < 0 || ::waitpid(child, &status, 0) != child ||
            !WIFEXITED(status)) {
            return -1;
        }
        return WEXITSTATUS(status);
    }

    // scada-tagd with d1.p of c1, the simulator's pty with unit 1 at
    // SIM_VALUE, the `rtu` channel c1 on it active, and the driver started
    // as DRIVER_UID. The driver, or nothing (with a failure).
    std::optional<ChildProcess> run_driver_on_the_pty(
        std::string_view channel_keys = {}) {
        start_tagd({{.name = "c1", .tags = {"d1.p"}}});
        const std::vector<std::uint16_t> ports = start_listeners({"gw"});
        if (ports.size() != 1) {
            ADD_FAILURE() << "no simulator";
            return std::nullopt;
        }
        activate("channels:\n" + channel("c1",
                                         "type: rtu, host: 127.0.0.1, port: " +
                                             std::to_string(ports.front()) +
                                             std::string(channel_keys),
                                         "d1"));
        std::optional<ChildProcess> driver =
            start_driver({"--store", store().string()});
        if (!driver.has_value()) {
            ADD_FAILURE() << "no driver";
            return std::nullopt;
        }
        observe();
        return driver;
    }

private:
    // The test's directory traversable, and the base and retain
    // directories in the database's group, as the other root tests do.
    [[nodiscard]] bool share_with_driver() const {
        const std::string retain =
            scada::test::tagd::retain_dir_for(base().string());
        return ::chmod(temp_dir().c_str(), TRAVERSABLE) == 0 &&
               ::chown(base().c_str(), 0, DB_GID) == 0 &&
               ::chown(retain.c_str(), 0, DB_GID) == 0;
    }

    // scada-test-as-user and scada-drv-modbus copied to `bin`, which the
    // driver's user can reach, and the drivers run through them.
    [[nodiscard]] bool copy_commands(const std::filesystem::path& bin) {
        std::error_code error;
        std::filesystem::create_directory(bin, error);
        if (error || ::chmod(bin.c_str(), RUNNABLE) != 0) {
            return false;
        }
        std::optional<std::vector<std::string>> as_user =
            copies_in(bin, command_from("SCADA_TEST_AS_USER_COMMAND", {}));
        std::optional<std::vector<std::string>> driver =
            copies_in(bin, command_from("SCADA_DRV_MODBUS_COMMAND", {}));
        if (!as_user.has_value() || !driver.has_value()) {
            return false;
        }
        run_driver_as(DRIVER_UID, DB_GID, std::move(*as_user),
                      std::move(*driver));
        return true;
    }

    // `command` with each absolute path to a regular file replaced by a
    // copy in `bin`, mode 0755; nothing if a copy fails.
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

// (a) and (b): the pty given to the driver's user is opened by that user;
// the simulator's own pty, given to nobody, is refused to it.
TEST_F(ModbusSerialAsUser, APtyOwnerOpensThePtyAndOnlyThem) {
    give_ptys_to(DRIVER_UID);
    ASSERT_EQ(start_listeners({"gw"}).size(), 1U);
    struct stat line {};
    ASSERT_EQ(::stat(pty_path(1).c_str(), &line), 0);
    EXPECT_EQ(line.st_uid, DRIVER_UID);
    EXPECT_EQ(line.st_mode & 0777U, 0600U);
    EXPECT_EQ(opens_as_driver(pty_path(1)), OPENED);
}

TEST_F(ModbusSerialAsUser, APtyGivenToNobodyIsRefusedToTheDriversUser) {
    ASSERT_EQ(start_listeners({"gw"}).size(), 1U);
    EXPECT_EQ(opens_as_driver(pty_path(1)), REFUSED);
}

// (c): the driver, run as the pty's owner, reads over it.
TEST_F(ModbusSerialAsUser, TheDriverAsThePtysOwnerReadsOverIt) {
    give_ptys_to(DRIVER_UID);
    std::optional<ChildProcess> driver = run_driver_on_the_pty();
    if (!driver.has_value()) {
        ADD_FAILURE() << "the driver did not start";
        return;
    }
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_FALSE(has(driver->err(), NO_ACCESS)) << driver->err();
}

// (d), the owner's ruling (b): a port the driver's user may not open is
// a failed open whose record names the install option. The channel keeps
// trying (its device CONNECTING, its point BAD with COMM_FAIL), never
// connected, and only at its reconnect back-off: over several back-offs
// the failed opens stay within one per 100 ms, the least back-off, so the
// port is not reopened in a loop (the SCADA review).
TEST_F(ModbusSerialAsUser, APortTheDriverMayNotOpenIsLoggedNamingTheOption) {
    const auto started = std::chrono::steady_clock::now();
    std::optional<ChildProcess> driver = run_driver_on_the_pty(QUICK_RECONNECT);
    if (!driver.has_value()) {
        ADD_FAILURE() << "the driver did not start";
        return;
    }
    EXPECT_TRUE(logs(*driver, R"(MESSAGE_ID="driver-connection-refused" )"
                              R"(CHANNEL="c1" )" +
                                  std::string(NO_ACCESS)));
    EXPECT_TRUE(waits_for_its_port("c1", "d1", "d1.p"));
    EXPECT_TRUE(eventually(handle("d1.p"), comm_fail));
    constexpr std::uint64_t SEVERAL = 5;
    EXPECT_TRUE(driver->wait_for_error(
        [](std::string_view err) { return failed_opens(err) >= SEVERAL; },
        WAIT_LIMIT))
        << driver->err();
    const std::int64_t elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started)
            .count();
    EXPECT_LE(failed_opens(driver->err()),
              static_cast<std::uint64_t>(elapsed_ms / LEAST_BACKOFF_MS) + 1)
        << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

}  // namespace
}  // namespace scada::test::driver_it
