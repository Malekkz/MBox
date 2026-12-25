// The cost of decision D-369 (#136 ruling c23.1): a restart that reuses the
// regions of its owners writes every tag that is not retained BAD with
// NOT_INIT, with its change entry, before the process is RUNNING. Measured
// at the reference load of the tag database contract (section 15, test 2:
// 50,000 tags over 10 owners), every record GOOD before the restart so
// that each write changes it and appends an entry. Reported as
// `reattach_mark_ms`, and held to a bound far under the 5 s of a restart
// of the data plane (reference 15.2), which also starts the generation and
// the services.
#include "attachment.h"
#include "layout.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::Result;
using Clock = std::chrono::steady_clock;

constexpr std::size_t REFERENCE_OWNERS = 10;
constexpr std::uint32_t TAGS_PER_OWNER = 5'000;
// Holds every entry of one owner's marks.
constexpr std::uint32_t RING_CAPACITY = 8'192;
// The bound of the marks of all owners of one restart.
constexpr double MARK_BOUND_MS = 500.0;
constexpr int RUNS = 5;
constexpr std::int64_t MARK_REAL_NS = 1'700'000'000'000'000'000;
constexpr std::int64_t MARK_MONO_NS = 1'000'000'000;

// Attaches the regions of owner `owner` in the directory `dir_fd`: created
// the first time, reused (and marked) after.
Result<OwnedOwner> attach(int dir_fd, std::size_t owner,
                          std::span<const TagType> types) {
    OwnerRegionsSpec spec;
    spec.generation = 1;
    spec.owner_index = owner;
    spec.name = "drv" + std::to_string(owner);
    spec.uid = ::geteuid();
    spec.tag_count = TAGS_PER_OWNER;
    spec.ring_capacity = RING_CAPACITY;
    spec.types = types;
    spec.mark_real_ns = MARK_REAL_NS;
    spec.mark_mono_ns = MARK_MONO_NS;
    std::uint32_t repaired = 0;
    std::string detail;
    return attach_owner_regions(dir_fd, spec, repaired, detail);
}

// A directory of its own, removed at the end.
class TempDir {
public:
    TempDir() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "reattach-mark-XXXXXX")
                .string();
        if (::mkdtemp(pattern.data()) != nullptr) {
            path_ = pattern;
        }
    }
    ~TempDir() {
        std::error_code ignored;
        if (!path_.empty()) {
            std::filesystem::remove_all(path_, ignored);
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

// Every record of `owned` as the previous life left it: GOOD, flags none.
void leave_good(const OwnedOwner& owned) {
    for (std::uint32_t slot = 0; slot < TAGS_PER_OWNER; ++slot) {
        auto& record = shared_at<TagRecord>(
            owned.tags.memory.bytes(),
            sizeof(RegionHeader) + (std::size_t{slot} * sizeof(TagRecord)));
        record.quality = to_raw(Quality::GOOD);
        record.quality_flags = 0;
    }
}

// Attaches every owner of the reference load in `dir_fd` once: the regions
// created, every record then left GOOD. False, with a failed expectation,
// if an attach failed or reused a region.
bool create_owners(int dir_fd, std::span<const TagType> types) {
    for (std::size_t owner = 0; owner < REFERENCE_OWNERS; ++owner) {
        const Result<OwnedOwner> created = attach(dir_fd, owner, types);
        if (!created.ok() || created.value().tags.reused) {
            ADD_FAILURE() << "owner " << owner << " was not created";
            return false;
        }
        leave_good(created.value());
    }
    return true;
}

// One restart of every owner: the time in ms of reusing (and marking) the
// regions of all of them, every record left GOOD again for the next one.
// Nothing, with a failed expectation, if an owner was not reused and marked.
std::optional<double> time_one_restart(int dir_fd,
                                       std::span<const TagType> types) {
    std::vector<OwnedOwner> owners;
    const Clock::time_point start = Clock::now();
    for (std::size_t owner = 0; owner < REFERENCE_OWNERS; ++owner) {
        Result<OwnedOwner> reused = attach(dir_fd, owner, types);
        if (!reused.ok()) {
            ADD_FAILURE() << reused.status().message();
            return std::nullopt;
        }
        owners.push_back(std::move(reused).value());
    }
    const double took_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    for (const OwnedOwner& owned : owners) {
        if (!owned.tags.reused || owned.marked != TAGS_PER_OWNER) {
            ADD_FAILURE() << "owner " << owned.owner_index
                          << " was not reused and marked";
            return std::nullopt;
        }
        leave_good(owned);
    }
    return took_ms;
}

TEST(ReattachMark, TheMarksOfAReferenceLoadRestart) {
    const TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const scada::Fd directory = scada::tag::testing::open_directory(dir.path());
    ASSERT_TRUE(directory.valid());
    const std::vector<TagType> types(TAGS_PER_OWNER, TagType::FLOAT64);
    ASSERT_TRUE(create_owners(directory.get(), types));
    double best_ms = std::numeric_limits<double>::max();
    for (int run = 0; run < RUNS; ++run) {
        const std::optional<double> took =
            time_one_restart(directory.get(), types);
        if (!took.has_value()) {
            return;  // the failure is recorded
        }
        best_ms = std::min(best_ms, *took);
    }
    // The whole reuse of the regions, the marks included: the mark is the
    // part this decision adds, and the reuse without it is reported apart
    // in D-369.
    ::testing::Test::RecordProperty("reattach_mark_ms",
                                    std::to_string(best_ms));
    std::cout << "reattach_mark_ms=" << best_ms
              << " tags=" << (REFERENCE_OWNERS * TAGS_PER_OWNER) << "\n";
    EXPECT_LT(best_ms, MARK_BOUND_MS);
}

}  // namespace
