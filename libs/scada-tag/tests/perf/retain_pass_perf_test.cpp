// The time of scada-tagd's look at the retain directory (decision D-279,
// the single pass), against the 5 s of reference 15.2 for a restart of the
// data plane: `load_retained_many` for every owner, which is what one pass
// of the retain keeper reads, at the reference load (reference 15.3: 50,000
// tags, here one owner per simulated device) and at the bound of D-45
// (1,023 other owners' files), with 65,536 retained tags.
#include "retain_file.h"

#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <ratio>
#include <string>
#include <system_error>
#include <vector>

namespace {

using namespace scada::tag;

// The bound each pass is held to: well under the 5 s of a restart, which
// also starts the generation and the services.
constexpr double PASS_BOUND_MS = 1'000.0;
// What a pass may add to the memory of scada-tagd at 65,536 retained tags,
// against the 110 MiB of room under D-172's gate of 300 MiB.
constexpr long KIB_PER_MIB = 1'024;
constexpr long PASS_MEMORY_BOUND_KB = 64L * KIB_PER_MIB;
constexpr int RUNS = 3;
constexpr std::int64_t WRITTEN_TIME = 1'700'000'000'000'000'000;
constexpr std::int64_t BOOT_TIME = 1'000'000;
constexpr std::uint8_t BOOT = 7;

std::string tag_name(int owner, int tag) {
    return "plant.area" + std::to_string(owner) + ".point" +
           std::to_string(tag) + ".value";
}

std::string owner_name(int owner) {
    return "drv" + std::to_string(owner);
}

// The resident memory of this process, in kB, from /proc/self/status.
long resident_kb() {
    std::ifstream status("/proc/self/status");
    std::string key;
    long value = 0;
    while (status >> key) {
        if (key == "VmRSS:") {
            status >> value;
            return value;
        }
        status.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return 0;
}

// What one layout's passes measured.
struct Measured {
    double best_ms = std::numeric_limits<double>::max();
    long grown_kb = 0;
    std::size_t files_read = 0;
};

class RetainPass : public ::testing::Test {
protected:
    void SetUp() override {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "retain-pass-XXXXXX")
                .string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        root_ = pattern;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        dir_ = ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        ASSERT_GE(dir_, 0);
    }

    void TearDown() override {
        if (dir_ >= 0) {
            ::close(dir_);
        }
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    // `owners` files of `tags` retained values each, every owner's own.
    [[nodiscard]] ::testing::AssertionResult write_files(int owners, int tags) {
        names_.assign(static_cast<std::size_t>(owners), {});
        owner_names_.clear();
        for (int owner = 0; owner < owners; ++owner) {
            owner_names_.push_back(owner_name(owner));
            RetainFile file;
            file.written_time_ns = WRITTEN_TIME + owner;
            file.written_boottime_ns = BOOT_TIME + owner;
            file.boot_id.fill(BOOT);
            file.clock_synced = true;
            auto& names = names_.at(static_cast<std::size_t>(owner));
            names.reserve(static_cast<std::size_t>(tags));
            file.values.reserve(static_cast<std::size_t>(tags));
            for (int tag = 0; tag < tags; ++tag) {
                names.push_back(tag_name(owner, tag));
                file.values.push_back({names.back(), TagType::FLOAT64,
                                       static_cast<std::uint64_t>(tag), 1});
            }
            std::ranges::sort(file.values, {}, &RetainedValue::name);
            std::string detail;
            if (!write_retain_file(dir_, owner_names_.back(), file, detail)
                     .ok()) {
                return ::testing::AssertionFailure() << detail;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // The request of a pass: every owner, every tag of its own.
    [[nodiscard]] std::vector<OwnerWanted> requests() {
        wanted_.assign(names_.size(), {});
        std::vector<OwnerWanted> all;
        all.reserve(names_.size());
        for (std::size_t owner = 0; owner < names_.size(); ++owner) {
            wanted_[owner].reserve(names_[owner].size());
            for (const std::string& name : names_[owner]) {
                wanted_[owner].push_back({name, TagType::FLOAT64});
            }
            all.push_back({owner_names_[owner], wanted_[owner]});
        }
        return all;
    }

    // RUNS passes for every owner: the best time, and the growth of resident
    // memory over the first. Fails if a look is not whole.
    [[nodiscard]] ::testing::AssertionResult measure(std::size_t tags,
                                                     Measured& out) {
        const std::vector<OwnerWanted> all = requests();
        for (int run = 0; run < RUNS; ++run) {
            const long before = resident_kb();
            const auto start = std::chrono::steady_clock::now();
            const LoadedMany many = load_retained_many(dir_, ::getuid(), all);
            const double took = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
            if (run == 0) {
                out.grown_kb = resident_kb() - before;
            }
            out.best_ms = std::min(out.best_ms, took);
            out.files_read = many.files_read;
            const bool whole = std::ranges::all_of(
                many.owners, [tags](const LoadedValues& loaded) {
                    return loaded.complete && loaded.values.size() == tags;
                });
            if (!whole || many.owners.size() != all.size()) {
                return ::testing::AssertionFailure() << "a look not whole";
            }
        }
        std::cout << "retain pass: " << all.size() << " owners x " << tags
                  << " tags, " << out.files_read
                  << " files read: " << out.best_ms << " ms (bound "
                  << PASS_BOUND_MS << " ms), resident memory +" << out.grown_kb
                  << " kB\n";
        return ::testing::AssertionSuccess();
    }

private:
    std::filesystem::path root_;
    int dir_ = -1;
    std::vector<std::vector<std::string>> names_;
    std::vector<std::string> owner_names_;
    std::vector<std::vector<WantedValue>> wanted_;
};

// The reference load: 50,000 tags, one owner per simulated device.
TEST_F(RetainPass, TheReferenceLoadIsReadInOnePassWellUnderARestart) {
    constexpr int OWNERS = 300;
    constexpr int TAGS = 167;
    ASSERT_TRUE(write_files(OWNERS, TAGS));
    Measured measured;
    ASSERT_TRUE(measure(TAGS, measured));
    EXPECT_EQ(measured.files_read, static_cast<std::size_t>(OWNERS));
    EXPECT_LT(measured.best_ms, PASS_BOUND_MS);
}

// The bound of D-45: an owner and 1,023 other owners' files, 65,536
// retained tags; the memory the pass needs at that size.
TEST_F(RetainPass, TheBoundOf1023OtherFilesIsReadInOnePassWithinItsMemory) {
    constexpr int OWNERS = 1'024;
    constexpr int TAGS = 64;
    ASSERT_TRUE(write_files(OWNERS, TAGS));
    Measured measured;
    ASSERT_TRUE(measure(TAGS, measured));
    EXPECT_EQ(measured.files_read, static_cast<std::size_t>(OWNERS));
    EXPECT_LT(measured.best_ms, PASS_BOUND_MS);
    EXPECT_LT(measured.grown_kb, PASS_MEMORY_BOUND_KB);
}

}  // namespace
