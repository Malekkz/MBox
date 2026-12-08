// A driver process that cannot map a region of another process (tag
// database 3.3; decision D-271): its `sys.proc.drv-test.regions_refused`
// counts it and it logs `driver-regions-refused`; once the region can be
// mapped the count is 0 again. The refusal is made by permission: the
// driver runs as another user in the database's group, and the requester's
// command queue, which the driver consumes, is made readable by its owner
// alone, so the driver's `open` fails with EACCES. It must run as root to
// start the driver as another user: the CTest label `root` keeps it out of
// the presets that run unprivileged (`sudo ctest --preset root`).

#include "driver_fixture.h"
#include "requester.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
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

class RegionsRefusedAsUser : public DriverProcess {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test starts the driver as another user and must run as "
               "root: sudo ctest --preset root";
        DriverProcess::SetUp();
        ASSERT_FALSE(HasFailure());
        const std::filesystem::path top = base().parent_path();
        ASSERT_EQ(::chmod(top.c_str(), TRAVERSABLE), 0);
        // scada-tagd (root here) keeps its directories; the driver reaches
        // them through their group.
        ASSERT_EQ(::chown(base().c_str(), 0, DB_GID), 0);
        const std::string retain =
            scada::test::tagd::retain_dir_for(base().string());
        ASSERT_EQ(::chown(retain.c_str(), 0, DB_GID), 0);
        const std::filesystem::path bin = top / "bin";
        ASSERT_EQ(::mkdir(bin.c_str(), RUNNABLE), 0);
        const std::optional<std::vector<std::string>> as_user =
            copies_in(bin, command_from("SCADA_TEST_AS_USER_COMMAND", {}));
        const std::optional<std::vector<std::string>> driver =
            copies_in(bin, command_from("SCADA_DRV_TEST_COMMAND", {}));
        ASSERT_TRUE(as_user.has_value() && driver.has_value())
            << "cannot copy the executables to " << bin;
        run_driver_as(DRIVER_UID, DB_GID, *as_user, *driver);
    }

    // The file of the queue `name` in generation 1.
    [[nodiscard]] std::filesystem::path queue_file(
        const std::string& name) const {
        return base() / "gen-1" / name;
    }

private:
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
    with_requester({.sources = {"cmd"}});
    start_tagd({{.name = "line1", .tags = {"d1.v"}}});
    const std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"});
    ASSERT_NE(requester, nullptr);
    // The request queue, the requester's: readable by its owner alone.
    const std::filesystem::path queue = queue_file("cmd.test.cmd");
    ASSERT_EQ(::chmod(queue.c_str(), OWNER_ONLY), 0) << queue;
    std::optional<ChildProcess> sim = start_sim({"--set", "1", "0", "0", "5"});
    ASSERT_TRUE(sim.has_value());
    std::optional<ChildProcess> driver = start_driver(
        joined(std::vector<std::string>{"--source", "cmd"},
               tcp_channel("line1", port_of(*sim)), device("d1", 1, "0")));
    ASSERT_TRUE(driver.has_value());
    observe();
    const std::uint32_t refused = handle("sys.proc.drv-test.regions_refused");
    EXPECT_TRUE(eventually(refused, [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && value.value >= 1;
    })) << driver->err();
    EXPECT_TRUE(logs(*driver, R"(MESSAGE_ID="driver-regions-refused")"));

    // Readable by the group again: mapped at the next look, about a second
    // later (TD 8.4), and nothing is refused.
    ASSERT_EQ(::chmod(queue.c_str(), REGION_MODE), 0);
    EXPECT_TRUE(eventually(refused, [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_GOOD && value.value == 0;
    })) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

}  // namespace
