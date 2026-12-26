// The cost of decision D-369 (#136 ruling c23.1): a restart that reuses the
// regions of its owners writes every tag BAD with NOT_INIT and LOCAL_TIME,
// with its change entry, before the process is RUNNING. Measured for two
// loads, every record GOOD before the restart so that each write changes it
// and appends an entry:
//
// - the reference load of the tag database contract (section 15, test 2):
//   50,000 tags over 10 owners;
// - the tag set of the 300-device test (configuration schemas 14), as
//   validation builds it from `scada::test::modbus_300_tree`.
//
// Reported, not gated (the ruling's condition 3): `reattach_mark_ms` and
// `reattach_mark_300_ms`, the best of several restarts, for D-369. A restart
// of the data plane has 5 s (reference 15.2).
#include "attachment.h"
#include "layout.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"
#include "scada/test/modbus_300_tree.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iostream>
#include <limits>
#include <map>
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
constexpr std::uint32_t REFERENCE_TAGS_PER_OWNER = 5'000;
// Holds every entry of one owner's marks.
constexpr std::uint32_t REFERENCE_RING_CAPACITY = 8'192;
constexpr int RUNS = 5;
constexpr std::int64_t MARK_REAL_NS = 1'700'000'000'000'000'000;
constexpr std::int64_t MARK_MONO_NS = 1'000'000'000;

// One owner of a restart: the types of its tags, and its ring.
struct OwnerLoad {
    std::vector<TagType> types;
    std::uint32_t ring_capacity = 0;
};

// Attaches the regions of owner `owner`, of load `load`, in the directory
// `dir_fd`: created the first time, reused (and marked) after.
Result<OwnedOwner> attach(int dir_fd, std::size_t owner,
                          const OwnerLoad& load) {
    OwnerRegionsSpec spec;
    spec.generation = 1;
    spec.owner_index = owner;
    spec.name = "drv" + std::to_string(owner);
    spec.uid = ::geteuid();
    spec.tag_count = static_cast<std::uint32_t>(load.types.size());
    spec.ring_capacity = load.ring_capacity;
    spec.types = load.types;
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
void leave_good(const OwnedOwner& owned, std::size_t tag_count) {
    for (std::size_t slot = 0; slot < tag_count; ++slot) {
        auto& record = shared_at<TagRecord>(
            owned.tags.memory.bytes(),
            sizeof(RegionHeader) + (slot * sizeof(TagRecord)));
        record.quality = to_raw(Quality::GOOD);
        record.quality_flags = 0;
    }
}

// Attaches every owner of `loads` in `dir_fd` once: the regions created,
// every record then left GOOD. False, with a failed expectation, if an
// attach failed or reused a region.
bool create_owners(int dir_fd, std::span<const OwnerLoad> loads) {
    for (std::size_t owner = 0; owner < loads.size(); ++owner) {
        const Result<OwnedOwner> created = attach(dir_fd, owner, loads[owner]);
        if (!created.ok() || created.value().tags.reused) {
            ADD_FAILURE() << "owner " << owner << " was not created";
            return false;
        }
        leave_good(created.value(), loads[owner].types.size());
    }
    return true;
}

// One restart of every owner: the time in ms of reusing (and marking) the
// regions of all of them, every record left GOOD again for the next one.
// Nothing, with a failed expectation, if an owner was not reused and marked.
std::optional<double> time_one_restart(int dir_fd,
                                       std::span<const OwnerLoad> loads) {
    std::vector<OwnedOwner> owners;
    owners.reserve(loads.size());
    const Clock::time_point start = Clock::now();
    for (std::size_t owner = 0; owner < loads.size(); ++owner) {
        Result<OwnedOwner> reused = attach(dir_fd, owner, loads[owner]);
        if (!reused.ok()) {
            ADD_FAILURE() << reused.status().message();
            return std::nullopt;
        }
        owners.push_back(std::move(reused).value());
    }
    const double took_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    for (std::size_t owner = 0; owner < owners.size(); ++owner) {
        const std::size_t tag_count = loads[owner].types.size();
        if (!owners[owner].tags.reused || owners[owner].marked != tag_count) {
            ADD_FAILURE() << "owner " << owner << " was not reused and marked";
            return std::nullopt;
        }
        leave_good(owners[owner], tag_count);
    }
    return took_ms;
}

// The best of RUNS restarts of `loads`, reported under `property`.
void report_restarts(std::span<const OwnerLoad> loads,
                     const std::string& property) {
    const TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const scada::Fd directory = scada::tag::testing::open_directory(dir.path());
    ASSERT_TRUE(directory.valid());
    ASSERT_TRUE(create_owners(directory.get(), loads));
    double best_ms = std::numeric_limits<double>::max();
    for (int run = 0; run < RUNS; ++run) {
        const std::optional<double> took =
            time_one_restart(directory.get(), loads);
        if (!took.has_value()) {
            return;  // the failure is recorded
        }
        best_ms = std::min(best_ms, *took);
    }
    std::size_t tags = 0;
    for (const OwnerLoad& load : loads) {
        tags += load.types.size();
    }
    // The whole reuse of the regions, the marks included: the mark is the
    // part this decision adds, and the reuse without it is reported apart
    // in D-369.
    ::testing::Test::RecordProperty(property, std::to_string(best_ms));
    std::cout << property << "=" << best_ms << " owners=" << loads.size()
              << " tags=" << tags << "\n";
}

// The owners of the tag set that validation builds from the tree of the
// 300-device test, in the order of the tag set, the tree written under
// `root`. Empty, with a failed expectation, if it does not validate.
std::vector<OwnerLoad> loads_of_the_300_device_test(
    const std::filesystem::path& root) {
    for (const auto& [path, text] :
         scada::test::modbus_300_tree(scada::test::documentation_endpoints())) {
        const std::filesystem::path full = root / path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream(full, std::ios::binary) << text;
    }
    const Result<scada::conf::Validation> validated =
        scada::conf::validate_and_expand(root, scada::conf::Users::offline());
    if (!validated.ok() || !validated.value().tag_set.has_value()) {
        ADD_FAILURE() << "the tree of the 300-device test did not validate";
        return {};
    }
    const TagSet& tag_set = validated.value().tag_set->tag_set;
    std::map<std::string, std::size_t, std::less<>> index_of;
    std::vector<OwnerLoad> loads;
    for (const OwnerDefinition& owner : tag_set.owners) {
        index_of.emplace(owner.name, loads.size());
        loads.push_back(OwnerLoad{.types = {},
                                  .ring_capacity = owner.change_ring_capacity});
    }
    for (const TagDefinition& tag : tag_set.tags) {
        const auto found = index_of.find(tag.owner);
        if (found == index_of.end()) {
            ADD_FAILURE() << "tag " << tag.name << " has no owner";
            return {};
        }
        loads[found->second].types.push_back(tag.type);
    }
    return loads;
}

TEST(ReattachMark, TheMarksOfAReferenceLoadRestart) {
    const std::vector<OwnerLoad> loads(
        REFERENCE_OWNERS,
        OwnerLoad{.types = std::vector<TagType>(REFERENCE_TAGS_PER_OWNER,
                                                TagType::FLOAT64),
                  .ring_capacity = REFERENCE_RING_CAPACITY});
    report_restarts(loads, "reattach_mark_ms");
}

TEST(ReattachMark, TheMarksOfARestartOfThe300DeviceTest) {
    const TempDir tree;
    ASSERT_FALSE(tree.path().empty());
    const std::vector<OwnerLoad> loads =
        loads_of_the_300_device_test(tree.path());
    ASSERT_FALSE(loads.empty());
    report_restarts(loads, "reattach_mark_300_ms");
}

}  // namespace
