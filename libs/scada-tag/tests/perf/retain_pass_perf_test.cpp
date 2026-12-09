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
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace scada::tag;

// The bound each pass is held to: well under the 5 s of a restart, which
// also starts the generation and the services.
constexpr double PASS_BOUND_MS = 1'000.0;
// What a pass may add to the memory of scada-tagd at 65,536 retained tags,
// against the 110 MiB of room under D-172's gate of 300 MiB.
constexpr long PASS_MEMORY_BOUND_KB = 64L * 1024L;
constexpr int RUNS = 3;
constexpr std::int64_t WRITTEN_TIME = 1'700'000'000'000'000'000;
constexpr std::int64_t BOOT_TIME = 1'000'000;

std::string tag_name(int owner, int tag) {
    std::array<char, 64> text{};
    static_cast<void>(std::snprintf(text.data(), text.size(),
                                    "plant.area%04d.point%05d.value", owner,
                                    tag));
    return text.data();
}

std::string owner_name(int owner) {
    std::array<char, 32> text{};
    static_cast<void>(
        std::snprintf(text.data(), text.size(), "drv%04d", owner));
    return text.data();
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
        status.ignore(1024, '\n');
    }
    return 0;
}

class RetainPass : public ::testing::Test {
protected:
    void SetUp() override {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "retain-pass-XXXXXX")
                .string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        root_ = pattern;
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
    void write_files(int owners, int tags) {
        names_.clear();
        names_.resize(static_cast<std::size_t>(owners));
        for (int owner = 0; owner < owners; ++owner) {
            RetainFile file;
            file.written_time_ns = WRITTEN_TIME + owner;
            file.written_boottime_ns = BOOT_TIME + owner;
            file.boot_id.fill(7);
            file.clock_synced = true;
            auto& names = names_.at(static_cast<std::size_t>(owner));
            for (int tag = 0; tag < tags; ++tag) {
                names.push_back(tag_name(owner, tag));
                file.values.push_back({names.back(), TagType::FLOAT64,
                                       static_cast<std::uint64_t>(tag), 1});
            }
            std::ranges::sort(file.values, {}, &RetainedValue::name);
            std::string detail;
            ASSERT_TRUE(
                write_retain_file(dir_, owner_name(owner), file, detail).ok())
                << detail;
        }
    }

    // One pass for every owner: its time in ms, best of RUNS, and the
    // growth of resident memory over the first.
    void pass(int owners, int tags, double& best_ms, long& grown_kb,
              std::size_t& files_read) {
        std::vector<std::string> owner_names;
        std::vector<std::vector<WantedValue>> wanted(
            static_cast<std::size_t>(owners));
        std::vector<OwnerWanted> requests;
        for (int owner = 0; owner < owners; ++owner) {
            owner_names.push_back(owner_name(owner));
        }
        for (int owner = 0; owner < owners; ++owner) {
            auto& list = wanted.at(static_cast<std::size_t>(owner));
            for (const std::string& name :
                 names_.at(static_cast<std::size_t>(owner))) {
                list.push_back({name, TagType::FLOAT64});
            }
            requests.push_back(
                {owner_names.at(static_cast<std::size_t>(owner)), list});
        }
        best_ms = 1e18;
        grown_kb = 0;
        for (int run = 0; run < RUNS; ++run) {
            const long before = resident_kb();
            const auto start = std::chrono::steady_clock::now();
            const LoadedMany many =
                load_retained_many(dir_, ::getuid(), requests);
            const double took =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start)
                    .count();
            if (run == 0) {
                grown_kb = resident_kb() - before;
            }
            best_ms = std::min(best_ms, took);
            files_read = many.files_read;
            ASSERT_EQ(many.owners.size(), static_cast<std::size_t>(owners));
            for (const LoadedValues& loaded : many.owners) {
                ASSERT_TRUE(loaded.complete);
                ASSERT_EQ(loaded.values.size(), static_cast<std::size_t>(tags));
            }
        }
        std::printf(
            "retain pass: %d owners x %d tags, %zu files read: %.1f ms "
            "(bound %.0f ms), resident memory +%ld kB\n",
            owners, tags, files_read, best_ms, PASS_BOUND_MS, grown_kb);
    }

    [[nodiscard]] int dir() const { return dir_; }

private:
    std::filesystem::path root_;
    int dir_ = -1;
    std::vector<std::vector<std::string>> names_;
};

// The reference load: 50,000 tags, one owner per simulated device.
TEST_F(RetainPass, TheReferenceLoadIsReadInOnePassWellUnderARestart) {
    constexpr int OWNERS = 300;
    constexpr int TAGS = 167;
    ASSERT_NO_FATAL_FAILURE(write_files(OWNERS, TAGS));
    double best_ms = 0;
    long grown_kb = 0;
    std::size_t files_read = 0;
    ASSERT_NO_FATAL_FAILURE(pass(OWNERS, TAGS, best_ms, grown_kb, files_read));
    EXPECT_EQ(files_read, static_cast<std::size_t>(OWNERS));
    EXPECT_LT(best_ms, PASS_BOUND_MS);
}

// The bound of D-45: an owner and 1,023 other owners' files, 65,536
// retained tags; the memory the pass needs at that size.
TEST_F(RetainPass, TheBoundOf1023OtherFilesIsReadInOnePassWithinItsMemory) {
    constexpr int OWNERS = 1'024;
    constexpr int TAGS = 64;
    ASSERT_NO_FATAL_FAILURE(write_files(OWNERS, TAGS));
    double best_ms = 0;
    long grown_kb = 0;
    std::size_t files_read = 0;
    ASSERT_NO_FATAL_FAILURE(pass(OWNERS, TAGS, best_ms, grown_kb, files_read));
    EXPECT_EQ(files_read, static_cast<std::size_t>(OWNERS));
    EXPECT_LT(best_ms, PASS_BOUND_MS);
    EXPECT_LT(grown_kb, PASS_MEMORY_BOUND_KB);
}

}  // namespace
