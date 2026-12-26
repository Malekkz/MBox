// Unit tests for attach (contract, sections 3, 6.3 and 11.2): which process
// may attach, what happens to its own regions, the repair after a restart,
// and the regions of other processes mapped read-only. The side of
// scada-tagd is a GenerationHost in the test process.

#include "attachment.h"

#include "attach_fixture.h"
#include "change_ring.h"
#include "header_view.h"
#include "layout.h"
#include "own_region.h"
#include "peer_regions.h"
#include "region_file.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/liveness.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::MappedRegion;
using scada::Result;
using scada::StatusCode;
using scada::tag::testing::inode_of;
using scada::tag::testing::IO_TAG_COUNT;
using scada::tag::testing::mode_of;
using scada::tag::testing::names_in;
using scada::tag::testing::open_directory;
using scada::tag::testing::OWNER_IO;
using scada::tag::testing::PROCESS_IO;
using scada::tag::testing::QUEUE_CMD;
using scada::tag::testing::QUEUE_EVENTS;
using scada::tag::testing::SLOT_LABEL;
using scada::tag::testing::SLOT_LEVEL;
using scada::tag::testing::SLOT_NOTE;
using scada::tag::testing::SLOT_RUNNING;
using scada::tag::testing::STRING_SLOT_LABEL;
using scada::tag::testing::STRING_SLOT_NOTE;
using scada::tag::testing::UMASK_077;

constexpr mode_t REGION_MODE = 0640;
constexpr mode_t GENERATION_MODE = 03770;
// A layout version this library does not have.
// The layout version before this build's (issue #228), and one after it: a
// generation left by the build before an upgrade, and one left by a newer
// build before a rollback.
constexpr std::uint32_t EARLIER_LAYOUT_VERSION = 1;
static_assert(EARLIER_LAYOUT_VERSION < LAYOUT_VERSION);
constexpr std::uint32_t LATER_LAYOUT_VERSION = LAYOUT_VERSION + 1;
// What a test leaves in a record or a string slot to see whether it stays.
constexpr std::uint64_t KEPT_VALUE = 0x4045'0000'0000'0000U;
constexpr std::uint32_t EVEN_SEQ = 6;
constexpr std::uint32_t ODD_SEQ = 7;
constexpr mode_t NOT_STICKY_MODE = 0770;
constexpr std::uint16_t KEPT_LENGTH = 5;
// A process id no process of the test has.
constexpr pid_t OTHER_PID = 1;

using Attached = std::unique_ptr<Attachment>;

class Attach : public scada::tag::testing::AttachFixture {
protected:
    [[nodiscard]] AttachOptions options() const {
        return {
            .base_dir = base().string(), .retain_dir = {}, .tagd_uid = uid()};
    }

    [[nodiscard]] Result<Attached> attach(std::string_view process) {
        detail_.clear();
        return Attachment::attach(process, options(), detail_);
    }

    // Attaches and expects success; null otherwise.
    [[nodiscard]] Attached attached(std::string_view process) {
        Result<Attached> result = attach(process);
        EXPECT_TRUE(result.ok())
            << result.status().message() << ": " << detail_;
        return result.ok() ? std::move(result).value() : nullptr;
    }

    [[nodiscard]] const std::string& detail() const { return detail_; }

    [[nodiscard]] static TagRecord& record(std::span<std::byte> tags,
                                           std::size_t slot) {
        return shared_at<TagRecord>(
            tags, sizeof(RegionHeader) + (slot * sizeof(TagRecord)));
    }

    [[nodiscard]] static StringSlot& string_slot(std::span<std::byte> strings,
                                                 std::size_t slot) {
        return shared_at<StringSlot>(
            strings, sizeof(RegionHeader) + (slot * sizeof(StringSlot)));
    }

    [[nodiscard]] static std::uint32_t epoch_of(std::span<std::byte> changes) {
        return load_shared(
            shared_at<ChangeRingHeader>(changes, sizeof(RegionHeader)).epoch,
            std::memory_order_acquire);
    }

private:
    std::string detail_;
};

TEST_F(Attach, CreatesTheRegionsOfTheProcessAndNoOthers) {
    start_host();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(names_in(generation_dir()),
              (std::vector<std::string>{"changes.io", "events.io", "header",
                                        "proc.io", "proc.tagd", "result.io.web",
                                        "strings.io", "tags.io"}));
    const AttachmentStatus status = feeder->status();
    EXPECT_EQ(status.generation, 1U);
    EXPECT_EQ(status.state, GenerationState::RUNNING);
    EXPECT_EQ(status.process_index, PROCESS_IO);
    EXPECT_EQ(status.regions_created, 6U);
    EXPECT_EQ(status.regions_reused, 0U);
    EXPECT_EQ(status.records_repaired, 0U);

    // A process without tags creates its `proc` region and the queue it
    // produces.
    const Attached web = attached("web");
    ASSERT_NE(web, nullptr);
    EXPECT_TRUE(web->owners().empty());
    ASSERT_EQ(web->queues().size(), 1U);
    EXPECT_EQ(web->queues()[0].queue_id, QUEUE_CMD);
    EXPECT_EQ(web->status().regions_created, 2U);
    EXPECT_TRUE(std::filesystem::exists(generation_dir() / "cmd.io.web"));
}

TEST_F(Attach, Conformance11RegionsGetMode0640UnderUmask077) {
    start_host();
    const mode_t before = ::umask(UMASK_077);
    const Attached feeder = attached("io");
    ::umask(before);
    ASSERT_NE(feeder, nullptr);
    for (const char* name :
         {"proc.io", "tags.io", "strings.io", "changes.io", "events.io"}) {
        EXPECT_EQ(mode_of(generation_dir() / name), REGION_MODE) << name;
    }
    EXPECT_EQ(mode_of(generation_dir()), GENERATION_MODE);
}

// One region file as found on disk: what both ways to own an owner must
// make alike.
struct RegionFile {
    std::string name;
    std::uintmax_t size = 0;
    mode_t mode = 0;
    std::vector<char> bytes;

    friend bool operator==(const RegionFile&, const RegionFile&) = default;
    friend std::ostream& operator<<(std::ostream& out, const RegionFile& file) {
        return out << file.name << ": " << file.size << " bytes, mode "
                   << std::oct << file.mode << std::dec;
    }
};

std::vector<RegionFile> region_files(const std::filesystem::path& dir,
                                     std::span<const std::string_view> names) {
    std::vector<RegionFile> files;
    for (const std::string_view name : names) {
        const std::filesystem::path path = dir / name;
        // Through rdbuf, not std::istreambuf_iterator (D-382).
        const std::ifstream stream(path, std::ios::binary);
        std::ostringstream read;
        read << stream.rdbuf();
        const std::string bytes = std::move(read).str();
        files.push_back({.name = std::string(name),
                         .size = std::filesystem::file_size(path),
                         .mode = mode_of(path),
                         .bytes = {bytes.begin(), bytes.end()}});
    }
    return files;
}

// The spec scada-tagd would give `attach_owner_regions` for the owner `io`
// of the test configuration; its slots in name order are label, level,
// note, running. A reused region is marked with the times
// `mark_real_ns` and `mark_mono_ns` (decision D-369).
OwnerRegionsSpec io_regions_spec(std::uint32_t uid,
                                 std::span<const TagType> types,
                                 std::int64_t mark_real_ns = 0,
                                 std::int64_t mark_mono_ns = 0) {
    return {.generation = 1,
            .owner_index = OWNER_IO,
            .name = "io",
            .uid = uid,
            .tag_count = IO_TAG_COUNT,
            .string_slots = 2,
            .ring_capacity = MIN_CHANGE_RING_CAPACITY,
            .types = types,
            .restore = nullptr,
            .before_mark = nullptr,
            .mark_real_ns = mark_real_ns,
            .mark_mono_ns = mark_mono_ns};
}

// Success if `found` is in the initial state of a record of type `type`
// (contract, section 6), apart from its value.
::testing::AssertionResult is_initial(const TagRecord& found, TagType type) {
    const bool initial = found.seq == 0 && found.type == to_raw(type) &&
                         found.quality == to_raw(Quality::BAD) &&
                         found.quality_flags == to_raw(QualityFlag::NOT_INIT) &&
                         found.source_time_ns == 0 &&
                         found.update_time_ns == 0 &&
                         found.update_mono_ns == 0 && found.change_count == 0;
    return initial ? ::testing::AssertionSuccess()
                   : ::testing::AssertionFailure()
                         << "seq " << found.seq << ", type " << int{found.type}
                         << ", quality " << int{found.quality} << ", flags "
                         << found.quality_flags;
}

// Success if `found` holds the mark of decision D-369: BAD with NOT_INIT
// and LOCAL_TIME, its value aside.
::testing::AssertionResult is_marked(const TagRecord& found) {
    const bool marked =
        found.quality == to_raw(Quality::BAD) &&
        found.quality_flags ==
            (to_raw(QualityFlag::NOT_INIT) | to_raw(QualityFlag::LOCAL_TIME));
    return marked ? ::testing::AssertionSuccess()
                  : ::testing::AssertionFailure()
                        << "seq " << found.seq << ", quality "
                        << int{found.quality} << ", flags "
                        << found.quality_flags;
}

TEST_F(Attach, ANewTagsRegionHoldsTheInitialStateOfEveryRecord) {
    start_host();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(feeder->owners().size(), 1U);
    const OwnedOwner& owner = feeder->owners()[0];
    EXPECT_EQ(owner.owner_index, OWNER_IO);
    const std::span<std::byte> tags = owner.tags.memory.bytes();
    ASSERT_EQ(tags.size(), tags_region_size(IO_TAG_COUNT));

    EXPECT_TRUE(is_initial(record(tags, SLOT_LABEL), TagType::STRING));
    EXPECT_TRUE(is_initial(record(tags, SLOT_LEVEL), TagType::FLOAT64));
    EXPECT_TRUE(is_initial(record(tags, SLOT_NOTE), TagType::STRING));
    EXPECT_TRUE(is_initial(record(tags, SLOT_RUNNING), TagType::BOOL));
    // The value of a STRING record is its string slot.
    EXPECT_EQ(record(tags, SLOT_LABEL).value, STRING_SLOT_LABEL);
    EXPECT_EQ(record(tags, SLOT_NOTE).value, STRING_SLOT_NOTE);
    EXPECT_EQ(record(tags, SLOT_LEVEL).value, 0U);
    EXPECT_EQ(owner.strings.memory.bytes().size(), strings_region_size(2));
}

TEST_F(Attach, ANewRingAndANewQueueAreEmpty) {
    start_host();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(feeder->owners().size(), 1U);
    const auto& ring = shared_at<ChangeRingHeader>(
        feeder->owners()[0].changes.memory.bytes(), sizeof(RegionHeader));
    EXPECT_EQ(ring.capacity, MIN_CHANGE_RING_CAPACITY);
    EXPECT_EQ(ring.epoch, 0U);
    EXPECT_EQ(ring.write_seq, 0U);

    ASSERT_EQ(feeder->queues().size(), 2U);
    EXPECT_EQ(feeder->queues()[0].queue_id, QUEUE_EVENTS);
    const std::span<std::byte> bytes =
        feeder->queues()[0].region.memory.bytes();
    const auto& queue = shared_at<QueueHeader>(bytes, sizeof(RegionHeader));
    EXPECT_EQ(queue.capacity, DEFAULT_QUEUE_CAPACITY);
    EXPECT_EQ(queue.record_size, sizeof(EventRecord));
    EXPECT_EQ(queue.write_seq, 0U);
    // A queue region names the process that produces it.
    EXPECT_EQ(shared_at<RegionHeader>(bytes, 0).owner_index, PROCESS_IO);
}

TEST_F(Attach, TheProcessIsRunningWithAFreshHeartbeatAndDownAfterDetach) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), false);

    EXPECT_EQ(feeder->heartbeat(), SCADA_OK);
    // Conformance test 6: a process that stops cleanly reads as down at
    // once.
    feeder.reset();
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), true);
}

TEST_F(Attach, AProcessThatIsNotInTheProcessTableCannotAttach) {
    start_host();
    const Result<Attached> result = attach("stranger");
    EXPECT_EQ(result.status().code(), StatusCode::NOT_FOUND);
    EXPECT_NE(detail().find("stranger"), std::string::npos) << detail();
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "proc.stranger"));
}

TEST_F(Attach, AProcessRunningAsTheWrongUserCannotAttach) {
    start_host();
    // The header gives `guest` to another user than the one of the test.
    const Result<Attached> result = attach("guest");
    EXPECT_EQ(result.status().code(), StatusCode::PERMISSION_DENIED);
    EXPECT_NE(detail().find("not as user"), std::string::npos) << detail();
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "proc.guest"));
}

TEST_F(Attach, ANameThatIsNoProcessNameIsRefused) {
    start_host();
    for (const char* name :
         {"", "IO", "a/b", "../io", "0123456789012345678901234567890x"}) {
        EXPECT_EQ(attach(name).status().code(), StatusCode::INVALID_ARGUMENT)
            << name;
    }
}

TEST_F(Attach, Conformance10ASecondProcessOfTheSameNameIsRefused) {
    start_host();
    const Attached first = attached("io");
    ASSERT_NE(first, nullptr);
    const ino_t tags = inode_of(generation_dir() / "tags.io");
    const Result<Attached> second = attach("io");
    EXPECT_EQ(second.status().code(), StatusCode::ALREADY_EXISTS);
    // The refused one changed nothing: the first is still running on its
    // regions.
    EXPECT_EQ(inode_of(generation_dir() / "tags.io"), tags);
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), false);
}

TEST_F(Attach, Conformance09ABaseDirectoryWithTheWrongOwnerOrModeIsRefused) {
    start_host();
    AttachOptions wrong_owner = options();
    wrong_owner.tagd_uid = other_uid();
    std::string why;
    EXPECT_EQ(Attachment::attach("io", wrong_owner, why).status().code(),
              StatusCode::PERMISSION_DENIED);

    ASSERT_EQ(
        ::chmod(base().c_str(), scada::tag::testing::GROUP_WRITABLE_BASE_MODE),
        0);
    EXPECT_EQ(attach("io").status().code(), StatusCode::PERMISSION_DENIED);
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "proc.io"));
}

TEST_F(Attach, AGenerationDirectoryWithTheWrongModeIsRefused) {
    start_host();
    ASSERT_EQ(::chmod(generation_dir().c_str(), NOT_STICKY_MODE), 0);
    EXPECT_EQ(attach("io").status().code(), StatusCode::PERMISSION_DENIED);
}

TEST_F(Attach, WithoutABaseDirectoryOrAGenerationNothingIsAttached) {
    // No generation yet.
    EXPECT_EQ(attach("io").status().code(), StatusCode::UNAVAILABLE);
    AttachOptions nowhere = options();
    nowhere.base_dir = (root() / "nowhere").string();
    std::string why;
    EXPECT_EQ(Attachment::attach("io", nowhere, why).status().code(),
              StatusCode::UNAVAILABLE);
}

TEST_F(Attach, ACurrentThatIsNoLinkToAGenerationIsRefused) {
    start_host();
    drop_host();
    std::filesystem::remove(base() / "current");
    std::filesystem::create_symlink("elsewhere", base() / "current");
    EXPECT_EQ(attach("io").status().code(), StatusCode::DATA_CORRUPT);
    std::filesystem::remove(base() / "current");
    std::filesystem::create_directory(base() / "current");
    EXPECT_EQ(attach("io").status().code(), StatusCode::DATA_CORRUPT);
}

TEST_F(Attach, Conformance12AHeaderOfAnEarlierLayoutVersionIsRefused) {
    start_host();
    {
        const MappedRegion header = map_file("header");
        shared_at<RegionHeader>(header.bytes(), 0).layout_version =
            EARLIER_LAYOUT_VERSION;
    }
    EXPECT_EQ(attach("io").status().code(), StatusCode::UNSUPPORTED);
    EXPECT_NE(detail().find("layout version 1"), std::string::npos) << detail();
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "proc.io"));
}

// A rollback (issue #228): a build meets the generation of a newer build.
TEST_F(Attach, Conformance12AHeaderOfALaterLayoutVersionIsRefused) {
    start_host();
    {
        const MappedRegion header = map_file("header");
        shared_at<RegionHeader>(header.bytes(), 0).layout_version =
            LATER_LAYOUT_VERSION;
    }
    EXPECT_EQ(attach("io").status().code(), StatusCode::UNSUPPORTED);
    EXPECT_NE(
        detail().find("layout version " + std::to_string(LATER_LAYOUT_VERSION)),
        std::string::npos)
        << detail();
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "proc.io"));
}

TEST_F(Attach, ARetiringGenerationIsNotAttachedTo) {
    start_host();
    set_generation_state(GenerationState::RETIRING);
    EXPECT_EQ(attach("io").status().code(), StatusCode::FAILED_PRECONDITION);
    set_generation_state(GenerationState::BUILDING);
    EXPECT_EQ(attach("io").status().code(), StatusCode::UNAVAILABLE);
}

TEST_F(Attach, TheHeartbeatAndTheStatusReportARetiringGeneration) {
    start_host();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(feeder->heartbeat(), SCADA_OK);
    set_generation_state(GenerationState::RETIRING);
    EXPECT_EQ(feeder->heartbeat(), SCADA_E_RETIRING);
    EXPECT_EQ(feeder->status().state, GenerationState::RETIRING);
}

TEST_F(Attach, TheStatusFollowsTheLivenessOfTagd) {
    start_host();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    host().heartbeat(scada::monotonic_ns());
    EXPECT_EQ(feeder->status().tagd, DownReason::NONE);
    // A clean stop of scada-tagd is seen at once; the attachment keeps
    // working.
    host().stop();
    EXPECT_EQ(feeder->status().tagd, DownReason::NOT_RUNNING);
    EXPECT_EQ(feeder->heartbeat(), SCADA_OK);
}

// Section 6.3 and decision D-369 (#136 ruling c23.1): a restart reuses the
// regions and keeps the values, but writes every tag that is not retained
// BAD with NOT_INIT before the process is RUNNING, so that no record of the
// previous life reads GOOD; the write is that of section 6.1, change entry
// included.
TEST_F(Attach, ARestartReusesTheRegionsKeepsTheValuesAndMarksThem) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const ino_t tags_file = inode_of(generation_dir() / "tags.io");
    const ino_t proc_file = inode_of(generation_dir() / "proc.io");
    {
        const std::span<std::byte> tags =
            feeder->owners()[0].tags.memory.bytes();
        record(tags, SLOT_LEVEL).value = KEPT_VALUE;
        record(tags, SLOT_LEVEL).quality = to_raw(Quality::GOOD);
        record(tags, SLOT_LEVEL).seq = EVEN_SEQ;
    }
    feeder.reset();

    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(inode_of(generation_dir() / "tags.io"), tags_file);
    EXPECT_EQ(inode_of(generation_dir() / "proc.io"), proc_file);
    const AttachmentStatus status = feeder->status();
    EXPECT_EQ(status.regions_created, 0U);
    EXPECT_EQ(status.regions_reused, 6U);
    EXPECT_EQ(status.records_repaired, 0U);
    EXPECT_EQ(feeder->owners()[0].marked, IO_TAG_COUNT);
    EXPECT_EQ(status.records_marked, IO_TAG_COUNT);
    const TagRecord& level =
        record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL);
    EXPECT_EQ(level.value, KEPT_VALUE);
    EXPECT_TRUE(is_marked(level));
    EXPECT_EQ(level.seq, EVEN_SEQ + 2);
    EXPECT_GT(level.update_time_ns, 0);
    EXPECT_EQ(level.source_time_ns, level.update_time_ns);
    EXPECT_GT(level.update_mono_ns, 0);
    EXPECT_EQ(level.change_count, 1U);
    // Every record the mark changed has its change entry: all of them, since
    // even those still in their initial state gain LOCAL_TIME.
    EXPECT_EQ(ring_header(feeder->owners()[0].changes.memory.bytes()).write_seq,
              IO_TAG_COUNT);
}

// Leaves the regions of the owner `io` as its process leaves them when it
// dies in the middle of two writes: the number `plant.level` and the string
// `plant.note` have an odd sequence number. `plant.running` and
// `plant.label` are complete, with a value, a length and quality GOOD.
void leave_mid_write(const OwnedOwner& owner) {
    const std::span<std::byte> tags = owner.tags.memory.bytes();
    const std::span<std::byte> strings = owner.strings.memory.bytes();
    const auto record_at = [&](std::size_t slot) -> TagRecord& {
        return shared_at<TagRecord>(
            tags, sizeof(RegionHeader) + (slot * sizeof(TagRecord)));
    };
    for (const std::uint32_t slot :
         {SLOT_LABEL, SLOT_LEVEL, SLOT_NOTE, SLOT_RUNNING}) {
        record_at(slot).quality = to_raw(Quality::GOOD);
        record_at(slot).quality_flags = 0;
        record_at(slot).seq = EVEN_SEQ;
    }
    record_at(SLOT_LEVEL).value = KEPT_VALUE;
    record_at(SLOT_RUNNING).value = KEPT_VALUE;
    record_at(SLOT_LEVEL).seq = ODD_SEQ;
    record_at(SLOT_NOTE).seq = ODD_SEQ;
    for (const std::size_t slot : {STRING_SLOT_LABEL, STRING_SLOT_NOTE}) {
        shared_at<StringSlot>(
            strings, sizeof(RegionHeader) + (slot * sizeof(StringSlot)))
            .len = KEPT_LENGTH;
    }
}

// Success if `found` was repaired after ODD_SEQ (contract, section 6.3)
// and then marked (decision D-369): two writes, one of each.
::testing::AssertionResult is_repaired(const TagRecord& found) {
    const bool repaired = found.seq == ODD_SEQ + 3 && is_marked(found);
    return repaired ? ::testing::AssertionSuccess()
                    : ::testing::AssertionFailure()
                          << "seq " << found.seq << ", quality "
                          << int{found.quality} << ", flags "
                          << found.quality_flags;
}

// Success if `found`, a complete record as `leave_mid_write` left it, was
// marked by one write of section 6.1 (decision D-369); its value is kept.
::testing::AssertionResult is_kept_and_marked(const TagRecord& found) {
    const bool kept = found.seq == EVEN_SEQ + 2 && is_marked(found);
    return kept ? ::testing::AssertionSuccess()
                : ::testing::AssertionFailure()
                      << "seq " << found.seq << ", quality "
                      << int{found.quality} << ", flags "
                      << found.quality_flags;
}

// What `attach_owner_regions` did for the owner `io`: the files it left,
// the records it repaired and which regions it reused.
struct OwnedByRegions {
    std::vector<RegionFile> files;
    std::uint32_t repaired = 0;
    bool tags_reused = false;
    bool changes_reused = false;
};

// Owns `io` the way scada-tagd does, as the user `uid`, and says what it did
// in `owned_by`.
::testing::AssertionResult own_io_by_regions(
    const std::filesystem::path& dir, std::uint32_t uid,
    std::span<const std::string_view> names, OwnedByRegions& owned_by,
    std::int64_t mark_real_ns = 0, std::int64_t mark_mono_ns = 0) {
    const std::array<TagType, IO_TAG_COUNT> types{
        TagType::STRING, TagType::FLOAT64, TagType::STRING, TagType::BOOL};
    const scada::Fd directory = open_directory(dir);
    std::string failure;
    const Result<OwnedOwner> owned = attach_owner_regions(
        directory.get(),
        io_regions_spec(uid, types, mark_real_ns, mark_mono_ns),
        owned_by.repaired, failure);
    if (!owned.ok()) {
        return ::testing::AssertionFailure()
               << owned.status().message() << ": " << failure;
    }
    owned_by.tags_reused = owned.value().tags.reused;
    owned_by.changes_reused = owned.value().changes.reused;
    owned_by.files = region_files(dir, names);
    return ::testing::AssertionSuccess();
}

// Writes `files` back in place, owned by `uid`.
void put_back(const std::filesystem::path& dir,
              std::span<const RegionFile> files, std::uint32_t uid) {
    for (const RegionFile& file : files) {
        const std::filesystem::path path = dir / file.name;
        std::ofstream(path, std::ios::binary | std::ios::trunc)
            .write(file.bytes.data(),
                   static_cast<std::streamsize>(file.bytes.size()));
        ASSERT_EQ(::chown(path.c_str(), uid, static_cast<gid_t>(-1)), 0)
            << file.name;
    }
}

// Removes the files `names` of `dir`.
void remove_files(const std::filesystem::path& dir,
                  std::span<const std::string_view> names) {
    for (const std::string_view name : names) {
        EXPECT_TRUE(std::filesystem::remove(dir / name)) << name;
    }
}

// The field of type T at `offset` of the file `file`.
template <typename T>
T field_in(const RegionFile& file, std::size_t offset) {
    std::array<char, sizeof(T)> raw{};
    std::ranges::copy(
        std::span<const char>(file.bytes).subspan(offset, raw.size()),
        raw.begin());
    return std::bit_cast<T>(raw);
}

// The epoch of the change ring in the file `changes`.
std::uint32_t epoch_in(const RegionFile& changes) {
    std::array<char, sizeof(std::uint32_t)> raw{};
    std::ranges::copy(
        std::span<const char>(changes.bytes)
            .subspan(sizeof(RegionHeader) + offsetof(ChangeRingHeader, epoch),
                     raw.size()),
        raw.begin());
    return std::bit_cast<std::uint32_t>(raw);
}

// A user other than 0 to own the regions of scada-tagd's attach: this user,
// or another one when the test runs as root, since uid 0 would hide a
// region given to user 0 by mistake.
std::uint32_t non_root_owner(std::uint32_t self, std::uint32_t other) {
    return self != 0 ? self : other;
}

constexpr std::array<std::string_view, 3> IO_REGION_NAMES{
    "tags.io", "strings.io", "changes.io"};

// The two callers of the one attach path (`attach_owner_regions`; D-232,
// D-240): a process's attach, which adds its restore of retained values and
// its counts, and scada-tagd's own call make the same files for the same
// owner, with the same names, sizes, modes and contents.
TEST_F(Attach, BothCallersOfTheOwnerAttachMakeTheSameRegions) {
    start_host();
    std::vector<RegionFile> by_attach;
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        by_attach = region_files(generation_dir(), IO_REGION_NAMES);
    }
    remove_files(generation_dir(), IO_REGION_NAMES);

    OwnedByRegions by_regions;
    ASSERT_TRUE(own_io_by_regions(generation_dir(), uid(), IO_REGION_NAMES,
                                  by_regions));
    // All new: nothing reused, nothing to repair.
    EXPECT_FALSE(by_regions.tags_reused || by_regions.changes_reused ||
                 by_regions.repaired != 0);
    EXPECT_EQ(by_regions.files, by_attach);
}

// After a restart in the middle of two writes, both callers reuse the regions,
// repair the same two records (section 6.3; for scada-tagd, a `set_config`
// cut short) and increment the ring's epoch once.
TEST_F(Attach, BothCallersOfTheOwnerAttachRepairAReusedRegionAlike) {
    start_host();
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        leave_mid_write(feeder->owners()[0]);
    }
    const std::vector<RegionFile> left =
        region_files(generation_dir(), IO_REGION_NAMES);
    std::uint32_t repaired_by_attach = 0;
    std::vector<RegionFile> by_attach;
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        repaired_by_attach = feeder->status().records_repaired;
        by_attach = region_files(generation_dir(), IO_REGION_NAMES);
    }

    const std::uint32_t owner = non_root_owner(uid(), other_uid());
    put_back(generation_dir(), left, owner);
    // Decision D-369: scada-tagd's call marks with the time the process's
    // attach used, read from a record it marked, so that the files compare.
    const std::size_t running =
        sizeof(RegionHeader) + (std::size_t{SLOT_RUNNING} * sizeof(TagRecord));
    const RegionFile& tags_by_attach = by_attach.front();
    OwnedByRegions by_regions;
    ASSERT_TRUE(own_io_by_regions(
        generation_dir(), owner, IO_REGION_NAMES, by_regions,
        field_in<std::int64_t>(tags_by_attach,
                               running + offsetof(TagRecord, update_time_ns)),
        field_in<std::int64_t>(tags_by_attach,
                               running + offsetof(TagRecord, update_mono_ns))));
    EXPECT_TRUE(by_regions.tags_reused);
    EXPECT_TRUE(by_regions.changes_reused);
    EXPECT_EQ(repaired_by_attach, 2U);
    EXPECT_EQ(by_regions.repaired, repaired_by_attach);
    EXPECT_EQ(epoch_in(by_attach.back()), epoch_in(left.back()) + 1);
    EXPECT_EQ(by_regions.files, by_attach);
}

// A tags region whose record types no longer match is not reused: both
// callers replace it with the same new one.
TEST_F(Attach, BothCallersOfTheOwnerAttachReplaceAnUnusableRegionAlike) {
    start_host();
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        TagRecord& level =
            record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL);
        level.type = to_raw(TagType::INT64);
        level.quality = to_raw(Quality::GOOD);
    }
    const std::vector<RegionFile> left =
        region_files(generation_dir(), IO_REGION_NAMES);
    std::vector<RegionFile> by_attach;
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        EXPECT_FALSE(feeder->owners()[0].tags.reused);
        by_attach = region_files(generation_dir(), IO_REGION_NAMES);
    }

    put_back(generation_dir(), left, uid());
    OwnedByRegions by_regions;
    ASSERT_TRUE(own_io_by_regions(generation_dir(), uid(), IO_REGION_NAMES,
                                  by_regions));
    EXPECT_FALSE(by_regions.tags_reused);
    EXPECT_EQ(by_regions.files, by_attach);
}

TEST_F(Attach, Conformance07AnOwnerRestartRepairsItsRegion) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);

    // A reader that maps the regions of the owner before the restart and
    // keeps its mappings through it.
    const Attached web = attached("web");
    ASSERT_NE(web, nullptr);
    PeerRegions& peers = web->peers();
    const std::int64_t now = scada::monotonic_ns();
    peers.want(web->directory(), peers.tags_slot(OWNER_IO), now);
    peers.want(web->directory(), peers.strings_slot(OWNER_IO), now);
    const std::span<std::byte> seen_tags =
        peers.bytes(peers.tags_slot(OWNER_IO));
    const std::span<std::byte> seen_strings =
        peers.bytes(peers.strings_slot(OWNER_IO));
    ASSERT_FALSE(seen_tags.empty());
    ASSERT_FALSE(seen_strings.empty());

    leave_mid_write(feeder->owners()[0]);
    feeder.reset();
    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(feeder->status().records_repaired, 2U);

    // The reader sees the repair through the mappings it had: it did not
    // attach again.
    EXPECT_EQ(peers.bytes(peers.tags_slot(OWNER_IO)).data(), seen_tags.data());
    EXPECT_TRUE(is_repaired(record(seen_tags, SLOT_LEVEL)));
    EXPECT_TRUE(is_repaired(record(seen_tags, SLOT_NOTE)));
    // The string slot of the repaired record is empty.
    EXPECT_EQ(string_slot(seen_strings, STRING_SLOT_NOTE).len, 0);

    // Complete records keep their last value, a string its text, but are
    // marked BAD with NOT_INIT before the owner is RUNNING (D-369).
    EXPECT_TRUE(is_kept_and_marked(record(seen_tags, SLOT_RUNNING)));
    EXPECT_EQ(record(seen_tags, SLOT_RUNNING).value, KEPT_VALUE);
    EXPECT_TRUE(is_kept_and_marked(record(seen_tags, SLOT_LABEL)));
    EXPECT_EQ(string_slot(seen_strings, STRING_SLOT_LABEL).len, KEPT_LENGTH);
}

// The record of slot `slot` in the `tags` region `tags`.
TagRecord& io_record(std::span<std::byte> tags, std::size_t slot) {
    return shared_at<TagRecord>(
        tags, sizeof(RegionHeader) + (slot * sizeof(TagRecord)));
}

// Leaves the `tags` region of `io`, which an attach has just marked, as a
// process leaves it when it is killed in the middle of its marks: it had
// marked `plant.label` (slot 0) and was writing the mark of `plant.level`
// (slot 1); `plant.note` and `plant.running` are as the previous life left
// them, GOOD.
void leave_killed_mid_mark(std::span<std::byte> tags) {
    for (const std::uint32_t slot : {SLOT_NOTE, SLOT_RUNNING}) {
        io_record(tags, slot).quality = to_raw(Quality::GOOD);
        io_record(tags, slot).quality_flags = 0;
        io_record(tags, slot).seq = EVEN_SEQ + 2;
    }
    io_record(tags, SLOT_LEVEL).seq = EVEN_SEQ + 3;
}

// Success if every record of `io` in `tags` is complete and marked.
::testing::AssertionResult all_marked(std::span<std::byte> tags) {
    for (const std::uint32_t slot :
         {SLOT_LABEL, SLOT_LEVEL, SLOT_NOTE, SLOT_RUNNING}) {
        const TagRecord& found = io_record(tags, slot);
        if (!is_marked(found) || found.seq % 2 != 0) {
            return ::testing::AssertionFailure()
                   << "slot " << slot << ": " << is_marked(found).message();
        }
    }
    return ::testing::AssertionSuccess();
}

// Decision D-369, condition 2 of the ruling: a process that dies in the
// middle of its marks leaves some records marked, with their change
// entries, at most one record in the middle of its mark (odd sequence
// number), the others as the previous life left them, and its state
// STARTING (the process region is attached, and STARTING stored, before
// any owner). The state is built by hand: no kill lands between two marks
// deterministically, and these are all the states one can leave. The next
// attach marks every record again (the mark does not depend on what it
// finds), repairs the odd one first, and no record keeps GOOD.
TEST_F(Attach, AProcessKilledInTheMiddleOfItsMarksMarksEveryRecordAgain) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    // The first life ends cleanly: every record complete and GOOD.
    leave_mid_write(feeder->owners()[0]);
    io_record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL).seq =
        EVEN_SEQ;
    io_record(feeder->owners()[0].tags.memory.bytes(), SLOT_NOTE).seq =
        EVEN_SEQ;
    feeder.reset();

    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::uint64_t entries_of_second_life =
        ring_header(feeder->owners()[0].changes.memory.bytes()).write_seq;
    leave_killed_mid_mark(feeder->owners()[0].tags.memory.bytes());
    feeder.reset();

    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::span<std::byte> tags = feeder->owners()[0].tags.memory.bytes();
    EXPECT_EQ(feeder->status().records_repaired, 1U);
    EXPECT_EQ(feeder->status().records_marked, IO_TAG_COUNT);
    EXPECT_TRUE(all_marked(tags));
    // A complete record keeps the value the previous life left.
    EXPECT_EQ(io_record(tags, SLOT_RUNNING).value, KEPT_VALUE);
    // The odd record: repaired (one step), then marked (two).
    EXPECT_EQ(io_record(tags, SLOT_LEVEL).seq, EVEN_SEQ + 6);
    // Every record the mark changed has its change entry of this life; the
    // one the killed life had marked already is not changed again (section
    // 6.1), so marking twice is marking once.
    EXPECT_EQ(ring_header(feeder->owners()[0].changes.memory.bytes()).write_seq,
              entries_of_second_life + IO_TAG_COUNT - 1);
}

TEST_F(Attach, Conformance07EveryRestartOfAnOwnerIncrementsTheEpochOfItsRing) {
    start_host();
    Attached feeder = attached("io");
    const Attached web = attached("web");
    ASSERT_NE(feeder, nullptr);
    ASSERT_NE(web, nullptr);
    PeerRegions& peers = web->peers();
    peers.want(web->directory(), peers.changes_slot(OWNER_IO),
               scada::monotonic_ns());
    const std::span<std::byte> seen = peers.bytes(peers.changes_slot(OWNER_IO));
    ASSERT_FALSE(seen.empty());
    EXPECT_EQ(epoch_of(seen), 0U);

    // Every consumer of the ring learns of a restart from its epoch,
    // whether a record had to be repaired or not.
    leave_mid_write(feeder->owners()[0]);
    feeder.reset();
    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(epoch_of(seen), 1U);
    feeder.reset();
    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_EQ(epoch_of(seen), 2U);
    EXPECT_EQ(feeder->status().records_repaired, 0U);
}

TEST_F(Attach, AnUnreadyOrWrongSizedOwnRegionIsRemovedAndCreatedAgain) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    feeder.reset();

    const ino_t queue_file = inode_of(generation_dir() / "events.io");
    {
        const MappedRegion tags = map_file("tags.io");
        record(tags.bytes(), SLOT_LEVEL).quality = to_raw(Quality::GOOD);
        store_shared(shared_at<RegionHeader>(tags.bytes(), 0).ready, 0U,
                     std::memory_order_release);
    }
    std::filesystem::resize_file(generation_dir() / "changes.io",
                                 sizeof(RegionHeader));

    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    // A file that is removed gives its inode number back, so the number
    // shows which file stayed, not which one is new.
    EXPECT_EQ(inode_of(generation_dir() / "events.io"), queue_file);
    const AttachmentStatus status = feeder->status();
    EXPECT_EQ(status.regions_created, 2U);
    EXPECT_EQ(status.regions_reused, 4U);
    EXPECT_EQ(
        record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL).quality,
        to_raw(Quality::BAD));
    EXPECT_EQ(std::filesystem::file_size(generation_dir() / "changes.io"),
              changes_region_size(MIN_CHANGE_RING_CAPACITY));
    // A new ring starts at epoch 0: its consumers map it anew.
    EXPECT_EQ(epoch_of(feeder->owners()[0].changes.memory.bytes()), 0U);
}

TEST_F(Attach, AnOwnRegionWithOtherContentThanTheHeaderAsksForIsCreatedAgain) {
    start_host();
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    feeder.reset();
    {
        const MappedRegion tags = map_file("tags.io");
        record(tags.bytes(), SLOT_LEVEL).type = to_raw(TagType::BOOL);
        const MappedRegion ring = map_file("changes.io");
        shared_at<ChangeRingHeader>(ring.bytes(), sizeof(RegionHeader))
            .capacity = MIN_CHANGE_RING_CAPACITY * 2;
        const MappedRegion queue = map_file("events.io");
        shared_at<QueueHeader>(queue.bytes(), sizeof(RegionHeader))
            .record_size = sizeof(WriteResult);
    }
    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const AttachmentStatus status = feeder->status();
    EXPECT_EQ(status.regions_created, 3U);
    EXPECT_EQ(status.regions_reused, 3U);
    EXPECT_EQ(record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL).type,
              to_raw(TagType::FLOAT64));
    EXPECT_EQ(shared_at<QueueHeader>(feeder->queues()[0].region.memory.bytes(),
                                     sizeof(RegionHeader))
                  .record_size,
              sizeof(EventRecord));
}

TEST_F(Attach, Conformance09ASymbolicLinkUnderARegionNameIsNotFollowed) {
    start_host();
    const std::filesystem::path elsewhere = root() / "elsewhere";
    std::ofstream(elsewhere) << "untouched";
    std::filesystem::create_symlink(elsewhere, generation_dir() / "tags.io");

    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    // The link was the caller's own entry: removed, and the region created
    // in its place.
    EXPECT_TRUE(std::filesystem::is_regular_file(
        std::filesystem::symlink_status(generation_dir() / "tags.io")));
    EXPECT_EQ(std::filesystem::file_size(elsewhere), 9U);
}

TEST_F(Attach, Conformance10AProcessKilledWhileCreatingARegionAttachesAgain) {
    start_host();
    // What a process leaves that died between creating a region and
    // renaming it: the file under its temporary name, not ready.
    const std::string stale = temporary_name("tags.io", OTHER_PID);
    std::ofstream(generation_dir() / stale) << "half built";

    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / stale));
    EXPECT_EQ(feeder->status().regions_created, 6U);
}

TEST_F(Attach, ADirectoryUnderAnOwnRegionNameFailsTheAttach) {
    start_host();
    std::filesystem::create_directory(generation_dir() / "changes.io");
    EXPECT_EQ(attach("io").status().code(), StatusCode::DATA_CORRUPT);
    // The process did not come up half attached: it reads as down.
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), true);
}

TEST_F(Attach, AHeaderWithADamagedTagDirectoryFailsTheAttach) {
    start_host();
    Result<HeaderView> header = [&] {
        const scada::Fd directory =
            scada::tag::testing::open_directory(generation_dir());
        std::string why;
        return HeaderView::open(directory.get(), 1, uid(), why);
    }();
    ASSERT_TRUE(header.ok());
    {
        const MappedRegion bytes = map_file("header");
        copy_to(bytes.bytes(),
                header.value().contents().owners[OWNER_IO].slot_table_offset,
                header.value().contents().tag_count);
    }
    EXPECT_EQ(attach("io").status().code(), StatusCode::DATA_CORRUPT);
    EXPECT_FALSE(std::filesystem::exists(generation_dir() / "tags.io"));
}

// The permissions column (for example "r--s") of the line of
// /proc/self/maps whose range starts at `start`; empty if there is none.
std::string permissions_of_mapping_at(const void* start) {
    // /proc/self/maps writes the start of a range in lower-case hex.
    constexpr int HEX = 16;
    std::array<char, 2 * sizeof(std::uintptr_t)> digits{};
    const auto [end, error] =
        std::to_chars(digits.data(), digits.data() + digits.size(),
                      std::bit_cast<std::uintptr_t>(start), HEX);
    if (error != std::errc{}) {
        return {};
    }
    const std::string wanted = std::string(digits.data(), end) + "-";
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        if (line.starts_with(wanted)) {
            std::istringstream fields(line);
            std::string range;
            std::string permissions;
            fields >> range >> permissions;
            return permissions;
        }
    }
    return {};
}

TEST_F(Attach, RegionsOfOtherProcessesAreMappedReadOnly) {
    start_host();
    const Attached feeder = attached("io");
    const Attached web = attached("web");
    ASSERT_NE(feeder, nullptr);
    ASSERT_NE(web, nullptr);
    PeerRegions& peers = web->peers();
    peers.want(web->directory(), peers.tags_slot(OWNER_IO),
               scada::monotonic_ns());
    const std::span<std::byte> tags = peers.bytes(peers.tags_slot(OWNER_IO));
    ASSERT_EQ(tags.size(), tags_region_size(IO_TAG_COUNT));
    // The kernel holds the reader's mapping of the owner's region read-only
    // (reference 18.2: read-only mappings cannot write). The owner's own
    // mapping of the same file in this test process is read-write.
    EXPECT_EQ(permissions_of_mapping_at(tags.data()).substr(0, 2), "r-");
    EXPECT_EQ(permissions_of_mapping_at(
                  feeder->owners()[0].tags.memory.bytes().data())
                  .substr(0, 2),
              "rw");
    // What the owner writes, the reader sees.
    record(feeder->owners()[0].tags.memory.bytes(), SLOT_LEVEL).value =
        KEPT_VALUE;
    EXPECT_EQ(record(tags, SLOT_LEVEL).value, KEPT_VALUE);
}

TEST(TagRecords, RepairLeavesARegionWithoutOddRecordsAlone) {
    const std::array<TagType, 2> types{TagType::BOOL, TagType::STRING};
    const std::vector<std::byte> zero(
        static_cast<std::size_t>(tags_region_size(types.size())));
    scada::tag::testing::AlignedImage tags(zero);
    initialise_tag_records(tags.bytes(), types);
    const std::vector<std::byte> before(tags.bytes().begin(),
                                        tags.bytes().end());
    EXPECT_EQ(repair_tag_records(tags.bytes(), {}, types), 0U);
    EXPECT_TRUE(std::ranges::equal(tags.bytes(), before));
}

TEST(TagRecords,
     RepairOfAStringRecordWithoutAStringsRegionDoesNotReachOutside) {
    const std::array<TagType, 1> types{TagType::STRING};
    const std::vector<std::byte> zero(
        static_cast<std::size_t>(tags_region_size(types.size())));
    scada::tag::testing::AlignedImage tags(zero);
    initialise_tag_records(tags.bytes(), types);
    shared_at<TagRecord>(tags.bytes(), sizeof(RegionHeader)).seq = 1;
    EXPECT_EQ(repair_tag_records(tags.bytes(), {}, types), 1U);
    EXPECT_EQ(shared_at<TagRecord>(tags.bytes(), sizeof(RegionHeader)).seq, 2U);
}

}  // namespace
