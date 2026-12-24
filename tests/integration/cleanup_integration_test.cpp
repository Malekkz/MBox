// A killed test binary leaves no process and no directory behind (issue
// #64, decision D-48): the children of ChildProcess die with the test
// process, and the cleaner of TempDirectory removes its directory, also a
// configfs item (#107 slice 107-g).

#include "tagd_fixture.h"

#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/poll.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace scada::test::tagd {
namespace {

using scada::test::TempDirectory;
using scada::test::UniqueFd;

// scada-tagd and the two simulator processes.
constexpr std::size_t RUNNER_PROCESSES = 3;

// A descriptor that becomes readable when the process `pid` ends, whether
// or not it is a child of the test. Invalid if the process is already gone.
UniqueFd watch_process(int pid) {
    const auto pidfd =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
        ::syscall(SYS_pidfd_open, pid, 0U);
    return UniqueFd(static_cast<int>(pidfd));
}

// Waits until the process watched by `pidfd` has ended.
::testing::AssertionResult ends(const UniqueFd& pidfd) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        if (left.count() < 0) {
            return ::testing::AssertionFailure() << "still running";
        }
        pollfd wait{.fd = pidfd.get(), .events = POLLIN, .revents = 0};
        const int ready = ::poll(&wait, 1, static_cast<int>(left.count()) + 1);
        if (ready > 0) {
            return ::testing::AssertionSuccess();
        }
        if (ready < 0 && errno != EINTR) {
            return ::testing::AssertionFailure() << "poll failed";
        }
    }
}

std::optional<int> parse_pid(std::string_view text) {
    int pid = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), pid);
    if (error != std::errc{} || end != text.data() + text.size() || pid <= 0) {
        return std::nullopt;
    }
    return pid;
}

// What the killed runner printed.
struct RunnerReport {
    std::filesystem::path directory;
    std::optional<int> cleaner;
    std::vector<int> processes;
    bool complete = false;
};

// The rest of `line` after `prefix`, or nothing if it does not start so.
std::optional<std::string_view> after(std::string_view line,
                                      std::string_view prefix) {
    if (!line.starts_with(prefix)) {
        return std::nullopt;
    }
    return line.substr(prefix.size());
}

RunnerReport parse_report(std::string_view out) {
    RunnerReport report;
    while (!out.empty()) {
        const std::size_t end = out.find('\n');
        const std::string_view line = out.substr(0, end);
        out = end == std::string_view::npos ? std::string_view{}
                                            : out.substr(end + 1);
        if (const auto directory = after(line, "directory ")) {
            report.directory = std::string(*directory);
        } else if (const auto cleaner = after(line, "cleaner ")) {
            report.cleaner = parse_pid(*cleaner);
        } else if (const auto process = after(line, "process ")) {
            if (const std::optional<int> pid = parse_pid(*process)) {
                report.processes.push_back(*pid);
            }
        } else if (line == "ready") {
            report.complete = true;
        }
    }
    return report;
}

// Waits until `runner` has started its processes, and reads what it
// printed into `report`.
::testing::AssertionResult reports(ChildProcess& runner, RunnerReport& report) {
    const bool ready = runner.wait_for_output(
        [](std::string_view out) {
            return out.find("\nready\n") != std::string_view::npos;
        },
        WAIT_LIMIT);
    if (!ready) {
        return ::testing::AssertionFailure()
               << "no report: " << runner.out() << runner.err();
    }
    report = parse_report(runner.out());
    if (!report.complete || !report.cleaner.has_value() ||
        report.processes.size() != RUNNER_PROCESSES ||
        !std::filesystem::is_directory(report.directory)) {
        return ::testing::AssertionFailure()
               << "an incomplete report: " << runner.out();
    }
    return ::testing::AssertionSuccess();
}

// Watches every process of `report` and its cleaner, appending to
// `watched`. Fails if one of them is not running.
::testing::AssertionResult watch_all(const RunnerReport& report,
                                     std::vector<UniqueFd>& watched) {
    std::vector<int> pids = report.processes;
    pids.push_back(report.cleaner.value_or(-1));
    for (const int pid : pids) {
        watched.push_back(watch_process(pid));
        if (!watched.back().valid()) {
            return ::testing::AssertionFailure()
                   << "process " << pid << " is not running";
        }
    }
    return ::testing::AssertionSuccess();
}

// Runs the runner's test `test`, kills the runner once its processes are
// up, and checks that they and the cleaner end and that the directory is
// gone. Returns the directory, empty if the runner was not started.
std::filesystem::path killed_runner_leaves_nothing(std::string_view test) {
    const std::vector<std::string> command = command_from(
        "SCADA_KILLED_RUNNER_COMMAND", {"--gtest_filter=" + std::string(test)});
    if (command.empty()) {
        return {};
    }
    std::optional<ChildProcess> runner = ChildProcess::start(command);
    if (!runner.has_value()) {
        ADD_FAILURE() << "could not start " << command.front();
        return {};
    }
    RunnerReport report;
    if (!reports(*runner, report)) {
        ADD_FAILURE() << "the runner did not report: " << runner->out()
                      << runner->err();
        return {};
    }
    // Watched while the runner still waits, so each is known to be alive.
    // The cleaner is the last.
    std::vector<UniqueFd> watched;
    EXPECT_TRUE(watch_all(report, watched));

    kill(*runner);

    // The cleaner ends once it has removed the directory.
    for (const UniqueFd& process : watched) {
        EXPECT_TRUE(ends(process));
    }
    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(report.directory, error))
        << report.directory;
    EXPECT_FALSE(error) << error.message();
    return report.directory;
}

TEST(KilledTestBinary, LeavesNoProcessAndNoDirectory) {
    (void)killed_runner_leaves_nothing(
        "KilledRunner.StartsProcessesAndWaitsToBeKilled");
}

// The same for a test whose directory is on tmpfs (D-332): a killed test
// leaves nothing in /dev/shm.
TEST(KilledTestBinary, LeavesNothingInDevShm) {
    const std::filesystem::path directory = killed_runner_leaves_nothing(
        "KilledRunnerOnTmpfs.StartsProcessesAndWaitsToBeKilled");
    if (!directory.empty()) {
        EXPECT_EQ(directory.parent_path(), std::filesystem::path("/dev/shm"))
            << directory;
    }
}

TEST(TempDirectory, IsRemovedAndItsCleanerEndsWhenDestroyed) {
    std::filesystem::path path;
    UniqueFd cleaner;
    {
        const std::optional<TempDirectory> temp =
            TempDirectory::create("scada-cleanup-it-");
        if (!temp.has_value()) {
            FAIL() << "no temporary directory";
        }
        path = temp->path();
        EXPECT_TRUE(path.is_absolute());
        EXPECT_TRUE(path.filename().string().starts_with("scada-cleanup-it-"));
        EXPECT_TRUE(std::filesystem::is_directory(path));
        cleaner = watch_process(temp->cleaner_pid());
        ASSERT_TRUE(cleaner.valid());
        std::filesystem::create_directory(path / "sub");
    }
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_TRUE(ends(cleaner));
}

TEST(TempDirectory, IsMadeInTheParentItIsGivenAndRemovedFromIt) {
    const std::optional<std::filesystem::path> shared_memory =
        tmpfs_shared_memory();
    if (!shared_memory.has_value()) {
        FAIL() << "/dev/shm is not a tmpfs";
    }
    const std::filesystem::path& parent = *shared_memory;
    std::filesystem::path path;
    bool existed = false;
    UniqueFd cleaner;
    {
        const std::optional<TempDirectory> temp =
            TempDirectory::create_in(parent, "scada-cleanup-it-");
        if (!temp.has_value()) {
            FAIL() << "no directory in " << parent;
        }
        path = temp->path();
        existed = std::filesystem::is_directory(path);
        cleaner = watch_process(temp->cleaner_pid());
    }
    EXPECT_EQ(path.parent_path(), parent);
    EXPECT_TRUE(path.filename().string().starts_with("scada-cleanup-it-"));
    EXPECT_TRUE(existed) << path;
    EXPECT_FALSE(std::filesystem::exists(path));
    // An invalid descriptor fails here too, at the wait's limit.
    EXPECT_TRUE(ends(cleaner));
}

TEST(TempDirectory, IsNotMadeInAParentThatDoesNotExist) {
    const std::optional<TempDirectory> temp = TempDirectory::create_in(
        "/nonexistent-scada-parent", "scada-cleanup-it-");
    EXPECT_FALSE(temp.has_value());
}

TEST(TempDirectory, NamesAreUnique) {
    const std::optional<TempDirectory> first =
        TempDirectory::create("scada-cleanup-it-");
    const std::optional<TempDirectory> second =
        TempDirectory::create("scada-cleanup-it-");
    if (!first.has_value() || !second.has_value()) {
        FAIL() << "no temporary directory";
    }
    EXPECT_NE(first->path(), second->path());
    EXPECT_NE(first->cleaner_pid(), second->cleaner_pid());
}

TEST(ChildProcess, ItsPipesHoldWhatItWritesWhileTheTestReadsNothing) {
    // 200,000 bytes to each output, more than the 64 KiB of a default pipe
    // and far more than the 4 KiB Linux gives one over its soft limit
    // (#194). The test reads neither pipe until the child has ended: with
    // pipes too small for it, the child blocks in its write for good.
    constexpr std::string_view WRITES =
        "head -c 200000 /dev/zero && head -c 200000 /dev/zero >&2";
    const std::vector<std::string> command{"sh", "-c", std::string(WRITES)};
    std::optional<ChildProcess> child = ChildProcess::start(command);
    if (!child.has_value()) {
        FAIL() << "the child did not start";
    }
    const UniqueFd pidfd = watch_process(child->pid());
    ASSERT_TRUE(pidfd.valid());
    EXPECT_TRUE(ends(pidfd));
    EXPECT_EQ(child->wait_for_exit(WAIT_LIMIT), 0);
    constexpr std::size_t WRITTEN = 200'000;
    EXPECT_EQ(child->out().size(), WRITTEN);
    EXPECT_EQ(child->err().size(), WRITTEN);
}

// A configfs item, such as a gpio-sim chip (TempDirectory::Removal::
// CONFIGFS): its directories go, deepest first, `live` is set to 0 first,
// and no file is ever unlinked; configfs removes the attributes with their
// directory and refuses to unlink them. Any file system shows it: here a
// file keeps its directory, as an attribute would not.
using Removal = TempDirectory::Removal;

std::string first_line(const std::filesystem::path& file) {
    std::ifstream text(file);
    std::string line;
    std::getline(text, line);
    return line;
}

// A gpio-sim chip's shape: two banks of lines, a `hog` below a line, and,
// if `attributes`, the files `live` (1) and `bank0/label`.
void make_item(const std::filesystem::path& top, bool attributes) {
    std::filesystem::create_directories(top / "bank0" / "line3" / "hog");
    std::filesystem::create_directories(top / "bank1" / "line0");
    if (attributes) {
        std::ofstream(top / "live") << "1\n";
        std::ofstream(top / "bank0" / "label") << "board\n";
    }
}

// What is left of an item made with attributes once it was removed: its
// attributes, `live` set to 0, and no directory but those that hold them.
::testing::AssertionResult only_attributes_left(
    const std::filesystem::path& top) {
    if (first_line(top / "live") != "0") {
        return ::testing::AssertionFailure() << "live is not 0";
    }
    if (first_line(top / "bank0" / "label") != "board") {
        return ::testing::AssertionFailure() << "a file was unlinked";
    }
    if (std::filesystem::exists(top / "bank0" / "line3") ||
        std::filesystem::exists(top / "bank1")) {
        return ::testing::AssertionFailure() << "a directory was left";
    }
    return ::testing::AssertionSuccess();
}

TEST(TempDirectoryConfigfs, EveryDirectoryIsRemovedDeepestFirst) {
    std::filesystem::path path;
    {
        const std::optional<TempDirectory> item =
            TempDirectory::create_in(std::filesystem::temp_directory_path(),
                                     "scada-cleanup-it-", Removal::CONFIGFS);
        if (!item.has_value()) {
            FAIL() << "no temporary directory";
        }
        path = item->path();
        make_item(path, false);
    }
    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(path, error)) << path;
}

TEST(TempDirectoryConfigfs, AFileIsNeverUnlinkedAndLiveIsSetToZero) {
    const std::optional<TempDirectory> outer =
        TempDirectory::create("scada-cleanup-it-");
    if (!outer.has_value()) {
        FAIL() << "no temporary directory";
    }
    std::filesystem::path path;
    {
        const std::optional<TempDirectory> item =
            TempDirectory::create_in(outer->path(), "item-", Removal::CONFIGFS);
        if (!item.has_value()) {
            FAIL() << "no item";
        }
        path = item->path();
        make_item(path, true);
    }
    EXPECT_TRUE(only_attributes_left(path));
}

// In a child: makes a configfs item with attributes in `parent`, writes
// "<cleaner pid> <path>" to `report` and ends without running any
// destructor, as a killed test process does.
[[noreturn]] void make_item_and_vanish(const std::filesystem::path& parent,
                                       int report) {
    const std::optional<TempDirectory> item =
        TempDirectory::create_in(parent, "item-", Removal::CONFIGFS);
    if (!item.has_value()) {
        ::_exit(1);
    }
    make_item(item->path(), true);
    const std::string text =
        std::to_string(item->cleaner_pid()) + " " + item->path().string();
    const bool sent = ::write(report, text.data(), text.size()) ==
                      static_cast<ssize_t>(text.size());
    ::_exit(sent ? 0 : 1);
}

// Forks a child that runs make_item_and_vanish in `parent`, and reads
// the cleaner's process id and the item's path from its report.
::testing::AssertionResult vanished_item(const std::filesystem::path& parent,
                                         int& cleaner,
                                         std::filesystem::path& path) {
    std::array<int, 2> pipe_ends{-1, -1};
    if (::pipe2(pipe_ends.data(), O_CLOEXEC) != 0) {
        return ::testing::AssertionFailure() << "no pipe";
    }
    const UniqueFd from_child(pipe_ends[0]);
    UniqueFd to_parent(pipe_ends[1]);
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/types.h>, which the check does not map
    const pid_t child = ::fork();
    if (child == 0) {
        make_item_and_vanish(parent, to_parent.get());
    }
    to_parent.reset();
    int status = 0;
    while (child > 0 && ::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    // NOLINTNEXTLINE(misc-include-cleaner): from <sys/wait.h>, which the check does not map
    if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return ::testing::AssertionFailure() << "the child failed";
    }
    constexpr std::size_t REPORT_BYTES = 4096;
    std::array<char, REPORT_BYTES> bytes{};
    const ssize_t count = ::read(from_child.get(), bytes.data(), bytes.size());
    const std::string_view text(
        bytes.data(), count > 0 ? static_cast<std::size_t>(count) : 0U);
    const std::size_t space = text.find(' ');
    const std::optional<int> pid = space == std::string_view::npos
                                       ? std::nullopt
                                       : parse_pid(text.substr(0, space));
    if (!pid.has_value()) {
        return ::testing::AssertionFailure() << "a bad report: " << text;
    }
    cleaner = *pid;
    path = text.substr(space + 1);
    return ::testing::AssertionSuccess();
}

// The cleaner removes a configfs item the same way when its test process
// ends first. The item holds files, so that a cleaner that removed
// everything fails the test; this one gives up after its 5 s (D-48).
TEST(TempDirectoryConfigfs, TheCleanerRemovesTheItemOfAVanishedTest) {
    const std::optional<TempDirectory> outer =
        TempDirectory::create("scada-cleanup-it-");
    if (!outer.has_value()) {
        FAIL() << "no temporary directory";
    }
    int cleaner = -1;
    std::filesystem::path path;
    ASSERT_TRUE(vanished_item(outer->path(), cleaner, path));
    // The cleaner ends once it has removed what it can; if it has
    // already ended, there is nothing to watch.
    const UniqueFd watched = watch_process(cleaner);
    if (watched.valid()) {
        EXPECT_TRUE(ends(watched));
    }
    EXPECT_TRUE(only_attributes_left(path));
}

// A removal that fails is reported, not passed over (D-348): an item with a
// file in it keeps its directory, since a configfs removal never unlinks a
// file. remove() returns false only once the cleaner, left end of file,
// has tried again for its 5 s and ended; the file is still there.
TEST(TempDirectoryConfigfs, AFailedRemovalIsReportedAfterTheCleanersTries) {
    const std::optional<TempDirectory> outer =
        TempDirectory::create("scada-cleanup-it-");
    if (!outer.has_value()) {
        FAIL() << "no temporary directory";
    }
    std::optional<TempDirectory> item =
        TempDirectory::create_in(outer->path(), "item-", Removal::CONFIGFS);
    if (!item.has_value()) {
        FAIL() << "no item";
    }
    make_item(item->path(), true);
    const UniqueFd cleaner = watch_process(item->cleaner_pid());
    ASSERT_TRUE(cleaner.valid());
    EXPECT_FALSE(item->remove());
    EXPECT_TRUE(ends(cleaner));
    EXPECT_EQ(first_line(item->path() / "bank0" / "label"), "board");
    EXPECT_FALSE(item->remove()) << "a second call gives the same result";
}

// Waits until the directory watched by `watch` has been opened `times`
// times itself (an event without a name), at most WAIT_LIMIT. False if it
// was not.
bool opened(const UniqueFd& watch, int times) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + WAIT_LIMIT;
    int seen = 0;
    constexpr std::size_t EVENT_BYTES = 4096;
    std::array<char, EVENT_BYTES> buffer{};
    while (seen < times) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        pollfd wait{.fd = watch.get(), .events = POLLIN, .revents = 0};
        if (left.count() < 0 ||
            ::poll(&wait, 1, static_cast<int>(left.count()) + 1) <= 0) {
            return false;
        }
        const ssize_t count = ::read(watch.get(), buffer.data(), buffer.size());
        for (ssize_t at = 0; at < count;) {
            std::array<char, sizeof(inotify_event)> bytes{};
            std::copy_n(buffer.begin() + at, bytes.size(), bytes.begin());
            const auto event = std::bit_cast<inotify_event>(bytes);
            seen += event.len == 0 && (event.mask & IN_OPEN) != 0 ? 1 : 0;
            at += static_cast<ssize_t>(sizeof event + event.len);
        }
    }
    return true;
}

// A removal whose first attempt is refused is tried again by the cleaner,
// and remove() reports the outcome of the tries. The item holds a file, so
// the first rmdir of its directory is refused; a thread unlinks the file
// once the directory has been opened a second time, which is the cleaner's
// first try after that refusal. remove() then reports the directory gone.
TEST(TempDirectoryConfigfs, TheCleanerTriesAgainAfterARefusedRemoval) {
    const std::optional<TempDirectory> outer =
        TempDirectory::create("scada-cleanup-it-");
    if (!outer.has_value()) {
        FAIL() << "no temporary directory";
    }
    std::optional<TempDirectory> item =
        TempDirectory::create_in(outer->path(), "item-", Removal::CONFIGFS);
    if (!item.has_value()) {
        FAIL() << "no item";
    }
    const std::filesystem::path path = item->path();
    std::filesystem::create_directories(path / "bank0" / "line0");
    std::ofstream(path / "obstacle") << "x\n";
    const UniqueFd watch(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
    ASSERT_TRUE(watch.valid());
    ASSERT_GE(::inotify_add_watch(watch.get(), path.c_str(), IN_OPEN), 0);
    bool unlinked = false;
    std::thread clearer([&] {
        if (opened(watch, 2)) {
            unlinked = ::unlink((path / "obstacle").c_str()) == 0;
        }
    });
    const bool removed = item->remove();
    clearer.join();
    EXPECT_TRUE(unlinked) << "the directory was not opened twice";
    EXPECT_TRUE(removed);
    std::error_code error;
    EXPECT_FALSE(std::filesystem::exists(path, error)) << path;
}

}  // namespace
}  // namespace scada::test::tagd
