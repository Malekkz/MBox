// Zone files are read beneath the zone directory (decision D-130; coding
// standard 10). Each case runs with openat2 (RESOLVE_BENEATH) and with the
// fallback that resolves the path in user space.

#include "../src/zone_file.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/zone_table.h"
#include "tzif_builder.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using detail::BeneathMethod;
using detail::open_failure;
using detail::open_retrying;
using detail::OPENAT2_ATTEMPTS;
using detail::Opened;
using detail::read_zone_file_beneath;

constexpr std::int32_t PLUS_ONE_S = 3600;
constexpr std::int64_t JUL01_1200_NS = 1'782'907'200'000'000'000;  // 2026

// A zone directory with one zone file, an alias of it inside the directory,
// links that lead out of it, a FIFO and a subdirectory; removed again when
// the test ends.
class ZoneDirectory {
public:
    ZoneDirectory()
        : base_(std::filesystem::temp_directory_path() /
                ("scada-zone-file-test-" + std::to_string(::getpid()))),
          zones_(base_ / "zones") {
        std::filesystem::remove_all(base_);
        std::filesystem::create_directories(zones_ / "Area");
        test::TzifSpec spec;
        spec.offsets = {PLUS_ONE_S};
        spec.footer = "<+01>-1";
        bytes_ = test::build_tzif(spec);
        write(zones_ / "Area" / "City", bytes_);
        write(base_ / "outside", bytes_);
        std::filesystem::create_directory_symlink("Area", zones_ / "Link");
        std::filesystem::create_symlink("Area/City", zones_ / "Alias");
        std::filesystem::create_symlink("../Area/City", zones_ / "Area" / "Up");
        std::filesystem::create_symlink("../outside", zones_ / "Escape");
        std::filesystem::create_symlink(base_ / "outside", zones_ / "Absolute");
        std::filesystem::create_directory_symlink("..", zones_ / "Parent");
        fifo_made_ =
            ::mkfifo((zones_ / "Fifo").c_str(), S_IRUSR | S_IWUSR) == 0;
    }
    ~ZoneDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }
    ZoneDirectory(const ZoneDirectory&) = delete;
    ZoneDirectory& operator=(const ZoneDirectory&) = delete;
    ZoneDirectory(ZoneDirectory&&) = delete;
    ZoneDirectory& operator=(ZoneDirectory&&) = delete;

    [[nodiscard]] Result<std::vector<std::byte>> read(
        const char* name, BeneathMethod method) const {
        return read_zone_file_beneath(zones_.string(), name, method);
    }
    [[nodiscard]] const std::filesystem::path& zones() const { return zones_; }
    [[nodiscard]] const std::vector<std::byte>& bytes() const { return bytes_; }
    [[nodiscard]] bool fifo_made() const { return fifo_made_; }

private:
    static void write(const std::filesystem::path& path,
                      const std::vector<std::byte>& bytes) {
        std::string text;
        text.reserve(bytes.size());
        for (const std::byte byte : bytes) {
            text.push_back(static_cast<char>(byte));
        }
        std::ofstream file(path, std::ios::binary);
        file << text;
    }

    std::filesystem::path base_;
    std::filesystem::path zones_;
    std::vector<std::byte> bytes_;
    bool fifo_made_ = false;
};

constexpr std::array<BeneathMethod, 2> METHODS{BeneathMethod::AUTOMATIC,
                                               BeneathMethod::RESOLVED};

TEST(ZoneFile, FileAndLinksInsideTheDirectoryAreRead) {
    const ZoneDirectory directory;
    for (const BeneathMethod method : METHODS) {
        for (const char* name :
             {"Area/City", "Alias", "Area/Up", "Link/City"}) {
            const auto bytes = directory.read(name, method);
            ASSERT_TRUE(bytes.ok()) << name;
            EXPECT_EQ(bytes.value(), directory.bytes()) << name;
        }
    }
}

TEST(ZoneFile, LinksThatLeadOutAreRefused) {
    const ZoneDirectory directory;
    for (const BeneathMethod method : METHODS) {
        for (const char* name : {"Escape", "Absolute", "Parent/outside"}) {
            EXPECT_EQ(directory.read(name, method).status().code(),
                      StatusCode::PERMISSION_DENIED)
                << name;
        }
    }
}

TEST(ZoneFile, AFifoOrADirectoryIsNotAZoneFileAndNeverBlocks) {
    const ZoneDirectory directory;
    ASSERT_TRUE(directory.fifo_made());
    for (const BeneathMethod method : METHODS) {
        EXPECT_EQ(directory.read("Fifo", method).status().code(),
                  StatusCode::DATA_CORRUPT);
        EXPECT_EQ(directory.read("Area", method).status().code(),
                  StatusCode::DATA_CORRUPT);
        EXPECT_EQ(directory.read("Area/Town", method).status().code(),
                  StatusCode::NOT_FOUND);
    }
}

// An open that fails with `error` for its first `failures` calls, then
// gives descriptor 3; counts its calls in `calls`.
class FlakyOpen {
public:
    FlakyOpen(int failures, int error, int& calls) noexcept
        : failures_(failures), error_(error), calls_(&calls) {}
    Opened operator()() const noexcept {
        ++*calls_;
        return *calls_ <= failures_ ? Opened{.descriptor = -1, .error = error_}
                                    : Opened{.descriptor = 3};
    }

private:
    int failures_;
    int error_;
    int* calls_;
};

TEST(ZoneFile, ALookupInterruptedByARenameIsTriedAgain) {
    int calls = 0;
    const Opened opened =
        open_retrying(FlakyOpen(OPENAT2_ATTEMPTS - 1, EAGAIN, calls));
    EXPECT_EQ(opened.descriptor, 3);
    EXPECT_EQ(calls, OPENAT2_ATTEMPTS);
}

TEST(ZoneFile, ALookupInterruptedEveryTimeIsUnavailable) {
    int calls = 0;
    const Opened opened =
        open_retrying(FlakyOpen(OPENAT2_ATTEMPTS, EAGAIN, calls));
    EXPECT_EQ(opened.descriptor, -1);
    EXPECT_EQ(calls, OPENAT2_ATTEMPTS);
    EXPECT_EQ(open_failure(opened.error).code(), StatusCode::UNAVAILABLE);
}

TEST(ZoneFile, OnlyAnInterruptedLookupIsTriedAgain) {
    int calls = 0;
    const Opened opened = open_retrying(FlakyOpen(1, ENOENT, calls));
    EXPECT_EQ(opened.error, ENOENT);
    EXPECT_EQ(calls, 1);
}

// A thread that renames `one` to `two` and back, one rename for each unit
// of a budget the test sets; counts the renames done. Stopped and joined
// when destroyed.
class BudgetedRenamer {
public:
    explicit BudgetedRenamer(std::filesystem::path one)
        : one_(std::move(one)),
          two_(one_.parent_path() / "two"),
          thread_([this] { run(); }) {}
    ~BudgetedRenamer() {
        stop_.store(true);
        thread_.join();
    }
    BudgetedRenamer(const BudgetedRenamer&) = delete;
    BudgetedRenamer& operator=(const BudgetedRenamer&) = delete;
    BudgetedRenamer(BudgetedRenamer&&) = delete;
    BudgetedRenamer& operator=(BudgetedRenamer&&) = delete;

    // Allows `count` renames from now on, replacing what was left.
    void allow(int count) { budget_.store(count); }
    [[nodiscard]] long renames() const { return renames_.load(); }

private:
    void run() {
        bool at_one = true;
        while (!stop_.load()) {
            int left = budget_.load();
            if (left <= 0 || !budget_.compare_exchange_weak(left, left - 1)) {
                continue;
            }
            const std::filesystem::path& from = at_one ? one_ : two_;
            const std::filesystem::path& into = at_one ? two_ : one_;
            if (::rename(from.c_str(), into.c_str()) == 0) {
                at_one = !at_one;
                renames_.fetch_add(1);
            }
        }
    }

    std::filesystem::path one_;
    std::filesystem::path two_;
    std::atomic<bool> stop_{false};
    std::atomic<int> budget_{0};
    std::atomic<long> renames_{0};
    std::thread thread_;  // last: starts once the members above exist
};

// #216: the kernel fails an openat2 lookup through `..` with EAGAIN when any
// rename runs during it. A thread renames a file outside the zone directory
// while a zone behind a `..` link is read; without the retry about one read
// in twenty fails.
//
// #276, D-246: one rename fails at most one lookup (the next lookup waits
// for a rename in progress), so a read fails only when OPENAT2_ATTEMPTS
// renames fall inside it. The read promises to survive fewer, not an
// unbounded storm, so the renamer gets a budget of RENAMES_PER_READ renames
// for each read. With at most one more still in flight from the read
// before, no more than RENAMES_PER_READ + 1 of the test's renames overlap a
// read, however slow the machine; the rest of the bound is margin for
// renames elsewhere on the system.
TEST(ZoneFile, AZoneBehindAParentLinkIsReadWhileFilesAreRenamed) {
    constexpr long READS = 20'000;
    constexpr int RENAMES_PER_READ = OPENAT2_ATTEMPTS / 2;
    static_assert(RENAMES_PER_READ + 1 < OPENAT2_ATTEMPTS);
    // The reads go on until there were READS of them and the renamer did
    // at least MIN_RENAMES renames, so the test cannot pass with a renamer
    // that was late or starved; on a loaded machine it reads for longer.
    // The renamer is never waited for read by read, which would cost a
    // handover of the CPU per read there. The time is bounded.
    constexpr long MIN_RENAMES = READS / 2;
    const ZoneDirectory directory;
    const std::filesystem::path one = directory.zones().parent_path() / "one";
    std::ofstream(one).close();
    long reads = 0;
    int failures = 0;
    long renames = 0;
    bool late = false;
    {
        BudgetedRenamer renamer(one);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((reads < READS || renamer.renames() < MIN_RENAMES) && !late) {
            renamer.allow(RENAMES_PER_READ);
            if (!directory.read("Area/Up", BeneathMethod::AUTOMATIC).ok()) {
                ++failures;
            }
            ++reads;
            late = std::chrono::steady_clock::now() > deadline;
        }
        renames = renamer.renames();
    }
    EXPECT_FALSE(late) << "the renamer did not keep up: " << renames
                       << " renames in " << reads << " reads";
    EXPECT_EQ(failures, 0) << "of " << reads << " reads, " << renames
                           << " renames";
    EXPECT_GE(renames, MIN_RENAMES);
}

TEST(ZoneFile, TheDirectoryMustBeAnAbsolutePath) {
    for (const BeneathMethod method : METHODS) {
        EXPECT_EQ(read_zone_file_beneath("zones", "Area/City", method)
                      .status()
                      .code(),
                  StatusCode::INVALID_ARGUMENT);
        EXPECT_EQ(
            read_zone_file_beneath("", "Area/City", method).status().code(),
            StatusCode::INVALID_ARGUMENT);
    }
}

TEST(ZoneFile, BuildReadsTheDirectoryOfTzdir) {
    const ZoneDirectory directory;
    // NOLINTBEGIN(concurrency-mt-unsafe): the unit tests run on one thread
    ::setenv("TZDIR", directory.zones().c_str(), 1);
    const auto alias = ZoneTable::build("Alias");
    const auto escape = ZoneTable::build("Escape");
    ::setenv("TZDIR", "zones", 1);
    const auto relative = ZoneTable::build("Alias");
    ::unsetenv("TZDIR");
    // NOLINTEND(concurrency-mt-unsafe)
    ASSERT_TRUE(alias.ok());
    const UtcTime noon = alias.value().to_utc(JUL01_1200_NS);
    EXPECT_FALSE(noon.uncertain);
    EXPECT_EQ(noon.utc_ns,
              JUL01_1200_NS - (std::int64_t{PLUS_ONE_S} * 1'000'000'000));
    EXPECT_EQ(escape.status().code(), StatusCode::PERMISSION_DENIED);
    EXPECT_EQ(relative.status().code(), StatusCode::INVALID_ARGUMENT);
}

TEST(ZoneNames, NamesTheSystemChoosesAreNotZoneNames) {
    for (const char* name : {"localtime", "posixrules", "posix/Europe/Berlin",
                             "right/Europe/Berlin", "posix", "right"}) {
        EXPECT_FALSE(is_zone_name(name)) << name;
        EXPECT_EQ(ZoneTable::build(name).status().code(),
                  StatusCode::INVALID_ARGUMENT)
            << name;
    }
    for (const char* name : {"Europe/Berlin", "Etc/UTC", "Posix/x", "rightx"}) {
        EXPECT_TRUE(is_zone_name(name)) << name;
    }
}

}  // namespace
}  // namespace scada::driver
