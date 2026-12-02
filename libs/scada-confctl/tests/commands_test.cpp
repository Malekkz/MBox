// The entry of the config commands (decision D-207): C-1 before anything is
// opened, the lock times the help text gives, and the one assignment of
// `allow_test_build` (D-203).

#include "confctl_fixture.h"

#include "scada/common/result.h"
#include "scada/confchild/child.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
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
                                           .json = false},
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
    }
}

TEST_F(Commands, NothingStagedIsNotValidated) {
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                       .source = {},
                                       .json = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_EQ(err.str(),
              "scadactl: nothing is staged: run scadactl config stage first\n");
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
                                       .json = false},
                         context(), out, err),
              EXIT_FAILED);
    EXPECT_NE(err.str().find("in use by scadactl config commit (pid "),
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
    EXPECT_EQ(times.validate_total, 760U);
    const std::string help = config_help();
    for (const std::string_view said :
         {"up to 60 s for the store lock", "up to 640 s (the validation",
          "60 s (each protocol's check)", "760 s in all", "A full disk refuses",
          "root only", "never set-user-id",
          "the author of a change is the\nreal uid"}) {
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
