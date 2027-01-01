// Unit tests of what the executable scada-io wires together (#107): its
// process name and its command line.

#include "scada/io/process.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/driver.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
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

// Each record a logger delivered, as "level|message|MESSAGE_ID".
class RecordsSink final : public LogSink {
public:
    explicit RecordsSink(std::vector<std::string>& lines) : lines_(&lines) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        try {
            std::string line = std::to_string(static_cast<int>(record.level));
            line.append("|").append(record.message);
            for (const LogField& field : record.fields) {
                if (field.key == "MESSAGE_ID") {
                    line.append("|").append(field.value);
                }
            }
            lines_->push_back(std::move(line));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    std::vector<std::string>* lines_;
};

// The records of warn_if_locked_pages_movable on a file holding `content`,
// or on no file at all when `content` is empty and `missing` is set.
std::vector<std::string> records_for(const std::string& content,
                                     bool missing = false) {
    std::vector<std::string> lines;
    const std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-io-compaction");
    EXPECT_TRUE(temp.has_value());
    if (!temp) {
        return lines;
    }
    const std::filesystem::path path = temp->path() / "setting";
    if (!missing) {
        std::ofstream file(path, std::ios::binary);
        file << content;
    }
    {
        Result<Logger> made =
            Logger::create(std::make_unique<RecordsSink>(lines),
                           LoggerOptions{.component = "scada-io-test",
                                         .min_level = LogLevel::DEBUG});
        EXPECT_TRUE(made.ok());
        if (!made.ok()) {
            return lines;
        }
        Logger logger = std::move(made).value();
        warn_if_locked_pages_movable(logger, path.string());
    }  // the logger's end delivers every record
    return lines;
}

// D-357: one WARNING when compaction can move locked pages, with its fixed
// MESSAGE_ID; nothing for any other content or no file.
TEST(Process, ASettingOfOneLogsOneWarning) {
    const std::string warning =
        std::to_string(static_cast<int>(LogLevel::WARNING)) +
        "|vm.compact_unevictable_allowed is 1: the kernel's compaction can "
        "move locked pages, and the scan thread can take a minor page "
        "fault|io-locked-pages-movable";
    EXPECT_EQ(records_for("1\n"), std::vector<std::string>{warning});
    EXPECT_EQ(records_for("1"), std::vector<std::string>{warning});
}

TEST(Process, AnyOtherSettingOrNoFileLogsNothing) {
    for (const char* content : {"0\n", "0", "", "\n", "2\n", "10\n", "1 \n",
                                " 1\n", "1\n1\n", "yes\n"}) {
        EXPECT_EQ(records_for(content), std::vector<std::string>{})
            << "content \"" << content << "\"";
    }
    EXPECT_EQ(records_for("", true), std::vector<std::string>{});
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

// The tests' assumption of realtime (DriverSettings::assume_realtime_for_tests,
// D-410) is no option of this program: a production command line can never
// arm 13.1's slow-call rule without SCHED_FIFO. A malformed command line.
TEST(Process, TheTestsRealtimeAssumptionIsRefused) {
    const std::array<const char*, 4> argv{"scada-io", "--store", "s",
                                          "--assume-realtime"};
    ::testing::internal::CaptureStderr();
    const int status = run_process(argv);
    const std::string err = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(status, driver::EXIT_USAGE);
    EXPECT_NE(err.find("--assume-realtime"), std::string::npos) << err;
}

}  // namespace
}  // namespace scada::io::test
