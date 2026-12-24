// Unit tests of what the executable scada-io wires together (#107): its
// process name and its command line.

#include "scada/io/process.h"
#include "scada/driver/driver.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io::test {
namespace {

// The options of `words` after the program's name, and what was written to
// the error stream.
struct Parsed {
    std::optional<ProcessOptions> options;
    std::string err;
};

Parsed parsed(std::initializer_list<const char*> words) {
    std::vector<const char*> argv{"scada-io"};
    argv.insert(argv.end(), words.begin(), words.end());
    std::ostringstream err;
    Parsed out;
    out.options = parse_options(argv, err);
    out.err = err.str();
    return out;
}

TEST(Process, TheProcessIsIo) {
    EXPECT_EQ(PROCESS, "io");
}

// The unit's command line: the version store only.
TEST(Process, TheStoreIsEnough) {
    const Parsed store = parsed({"--store", "/var/lib/scada/conf"});
    if (!store.options) {
        FAIL() << store.err;
    }
    EXPECT_EQ(store.options->store_dir, "/var/lib/scada/conf");
    EXPECT_TRUE(store.options->base_dir.empty());
    EXPECT_TRUE(store.options->retain_dir.empty());
    EXPECT_EQ(store.options->tagd_uid, -1);
}

// The stop step finds the record where scada-io makes it: both have the
// same default and the same option.
TEST(Process, TheRuntimeDirectoryHasADefaultAndAnOption) {
    const Parsed none = parsed({"--store", "s"});
    ASSERT_TRUE(none.options.has_value());
    EXPECT_EQ(none.options.value_or(ProcessOptions{}).runtime_dir,
              DEFAULT_RUNTIME_DIR);
    const Parsed given = parsed({"--store", "s", "--runtime-dir", "r"});
    ASSERT_TRUE(given.options.has_value());
    EXPECT_EQ(given.options.value_or(ProcessOptions{}).runtime_dir, "r");
}

TEST(Process, TheStopStepNamesItselfInItsMessages) {
    std::ostringstream err;
    EXPECT_FALSE(parse_options(std::vector<const char*>{"scada-io-safe"}, err,
                               Program::SAFE)
                     .has_value());
    EXPECT_TRUE(err.str().starts_with("scada-io-safe: --store is required"));
    EXPECT_NE(err.str().find("usage: scada-io-safe"), std::string::npos);
    EXPECT_NE(usage(Program::SAFE), usage());
}

TEST(Process, WithoutTheStoreTheCommandLineIsRefused) {
    const Parsed none = parsed({});
    EXPECT_FALSE(none.options.has_value());
    EXPECT_NE(none.err.find("--store is required"), std::string::npos);
    EXPECT_NE(none.err.find("usage:"), std::string::npos);
}

// The tag database's paths and scada-tagd's user, for tests.
TEST(Process, TheTagDatabaseOptionsAreTaken) {
    const Parsed all = parsed({"--store", "s", "--base-dir", "b",
                               "--retain-dir", "r", "--tagd-uid", "1000"});
    if (!all.options) {
        FAIL() << all.err;
    }
    EXPECT_EQ(all.options->base_dir, "b");
    EXPECT_EQ(all.options->retain_dir, "r");
    EXPECT_EQ(all.options->tagd_uid, 1000);
}

// Among the refused: a scan period, which no option sets (D-312), and
// `--check` reaching the option parser: run_process takes it first, alone
// (D-358).
TEST(Process, AMalformedCommandLineIsRefused) {
    for (const std::initializer_list<const char*> words :
         {std::initializer_list<const char*>{"--store"},
          {"--store", ""},
          {"--store", "s", "--period-ms", "1"},
          {"--store", "s", "--heartbeat-ms", "50"},
          {"--check"},
          {"--store", "s", "--tagd-uid", "-1"},
          {"--store", "s", "--tagd-uid", "4294967296"},
          {"--store", "s", "--tagd-uid", "12x"},
          {"--store", "--help"},
          {"--store", "s", "--base-dir", "--retain-dir", "r"},
          {"--store", "s", "--store", "t"},
          {"--store", "s", "--base-dir", "b", "--base-dir", "b"},
          {"--store", "s", "--retain-dir", "r", "--retain-dir", "q"},
          {"--store", "s", "--tagd-uid", "1", "--tagd-uid", "2"}}) {
        const Parsed one = parsed(words);
        EXPECT_FALSE(one.options.has_value()) << one.err;
        EXPECT_NE(one.err.find("usage:"), std::string::npos);
    }
}

TEST(Process, ARepeatedOptionIsRefusedWithItsReason) {
    const Parsed twice = parsed({"--store", "s", "--store", "t"});
    EXPECT_FALSE(twice.options.has_value());
    EXPECT_NE(twice.err.find("--store is given twice"), std::string::npos)
        << twice.err;
}

// run_process takes `--check` before the option parser (D-358); one that
// reaches it came after another argument.
TEST(Process, CheckAmongOtherOptionsIsRefusedWithItsReason) {
    const Parsed check = parsed({"--store", "s", "--check"});
    EXPECT_FALSE(check.options.has_value());
    EXPECT_NE(check.err.find("--check must be the only argument"),
              std::string::npos)
        << check.err;
    EXPECT_NE(usage().find("scada-io --check"), std::string_view::npos);
}

TEST(Process, HelpNeedsNoStore) {
    const Parsed help = parsed({"--help"});
    if (!help.options.has_value()) {
        FAIL() << "--help refused";
    }
    EXPECT_TRUE(help.options->help);
    EXPECT_NE(usage().find("--store DIR"), std::string_view::npos);
    EXPECT_NE(usage().find("10 ms"), std::string_view::npos);
}

// What scada-io-safe's main was told by `use_normal_scheduler` is logged,
// and does not end the step (D-349). The store does not exist, so the step
// ends there.
TEST(Process, TheStopStepSaysThatTheNormalSchedulerWasRefused) {
    const std::array<const char*, 3> argv{"scada-io-safe", "--store",
                                          "/nonexistent-scada-store"};
    const auto log_of = [&argv](int refusal) {
        ::testing::internal::CaptureStderr();
        EXPECT_EQ(run_safe_process(argv, refusal), driver::EXIT_ERROR);
        return ::testing::internal::GetCapturedStderr();
    };
    const std::string refused = log_of(EPERM);
    EXPECT_NE(refused.find("driver-thread-policy-inherited"), std::string::npos)
        << refused;
    EXPECT_NE(refused.find(R"(ERRNO="EPERM")"), std::string::npos) << refused;
    EXPECT_NE(refused.find("io-safe-not-loaded"), std::string::npos) << refused;
    const std::string normal = log_of(0);
    EXPECT_EQ(normal.find("driver-thread-policy-inherited"), std::string::npos)
        << normal;
}

// The hook stands for an allocation that fails once the HAL and the Driver
// are made: it says it ran, then throws.
void throw_bad_alloc() {
    static_cast<void>(std::fputs("the hook ran\n", stderr));
    throw std::bad_alloc();
}

[[noreturn]] void run_with_a_throwing_hook() {
    const std::array<const char*, 3> argv{"scada-io", "--store",
                                          "/nonexistent-scada-store"};
    TestHooks hooks;
    hooks.before_run = &throw_bad_alloc;
    std::_Exit(run_process(argv, hooks));
}

// Memory that runs out before the run is a failed start, EXIT_ERROR, and no
// exception leaves run_process. In a child process, since run_process
// blocks signals and locks the memory of its process (D-312).
TEST(ProcessDeathTest, MemoryThatRunsOutIsAFailedStart) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    // NOLINTNEXTLINE(scada-banned): the goto is inside the framework's death-test macro
    EXPECT_EXIT(run_with_a_throwing_hook(),
                ::testing::ExitedWithCode(driver::EXIT_ERROR), "the hook ran");
}

}  // namespace
}  // namespace scada::io::test
