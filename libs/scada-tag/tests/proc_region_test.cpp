// Unit tests for the `proc.<process>` region: the process that owns it and
// the process that watches it (contract, sections 10 and 11.2).

#include "proc_region.h"

#include "descriptors_used_up.h"
#include "layout.h"
#include "region_file.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/liveness.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::Fd;
using scada::MapAccess;
using scada::Result;
using scada::StatusCode;
using scada::tag::testing::inode_of;
using scada::tag::testing::mode_of;
using scada::tag::testing::open_directory;
using scada::tag::testing::touch;
using scada::tag::testing::UMASK_077;

constexpr std::uint32_t TIMEOUT_MS = 500;
constexpr std::int64_t TIMEOUT_NS = 500'000'000;
// Any time on the monotonic clock.
constexpr std::int64_t START_NS = 1'000'000'000'000;
// A value of ProcHeader.state that is no enumerator.
constexpr std::uint32_t NO_STATE = 77;
// Two short steps after START_NS, in ns, for the order of heartbeats.
constexpr std::int64_t EARLIER_NS = 5;
constexpr std::int64_t LATER_NS = 10;
// A file size that is not the size of the region.
constexpr off_t OTHER_SIZE = 4096;

// A clock that reads `NOW`: the second reading of a liveness check (#118).
template <std::int64_t NOW>
std::int64_t clock_at() noexcept {
    return NOW;
}

TEST(Liveness, EveryReasonHasAText) {
    EXPECT_EQ(to_string(DownReason::NONE), "not down");
    EXPECT_EQ(to_string(DownReason::REGION_MISSING), "region missing");
    EXPECT_EQ(to_string(DownReason::NOT_RUNNING), "not running");
    EXPECT_EQ(to_string(DownReason::HEARTBEAT_STALE), "heartbeat stale");
}

class ProcRegion : public scada::tag::testing::TempDatabase {
protected:
    void SetUp() override {
        TempDatabase::SetUp();
        directory_ = open_directory(base());
        ASSERT_TRUE(directory_.valid());
    }

    [[nodiscard]] int directory() const { return directory_.get(); }

    [[nodiscard]] static ProcRegionParameters parameters() {
        ProcRegionParameters wanted;
        wanted.process = "io";
        wanted.process_index = 1;
        wanted.generation = 4;
        wanted.queue_count = 3;
        wanted.uid = uid();
        return wanted;
    }

    [[nodiscard]] Result<OwnProcRegion> attach(
        const ProcRegionParameters& wanted = parameters()) {
        std::string detail;
        Result<OwnProcRegion> region =
            OwnProcRegion::attach(directory(), wanted, detail);
        if (!region.ok()) {
            EXPECT_FALSE(detail.empty());
        }
        return region;
    }

    // The region as another process sees it, or a failed assertion.
    [[nodiscard]] OpenedRegion open() {
        std::string detail;
        Result<OpenedRegion> region = open_region(
            directory(), "proc.io", proc_region_identity(parameters()),
            MapAccess::READ_WRITE, detail);
        EXPECT_TRUE(region.ok()) << detail;
        return region.ok() ? std::move(region).value() : OpenedRegion{};
    }

    // `clock` is read again only for a heartbeat more than the timeout
    // ahead of `now`; by default it reads START_NS, never the real clock.
    [[nodiscard]] DownReason observe(ProcProbe& probe, std::int64_t now,
                                     MonoClock clock = &clock_at<START_NS>) {
        return probe.observe(directory(), parameters(), TIMEOUT_MS, now, clock);
    }

    [[nodiscard]] std::filesystem::path path() const {
        return base() / "proc.io";
    }

private:
    Fd directory_;
};

TEST_F(ProcRegion, AttachCreatesTheRegionInStateStarting) {
    const mode_t previous = ::umask(UMASK_077);
    const Result<OwnProcRegion> region = attach();
    static_cast<void>(::umask(previous));
    ASSERT_TRUE(region.ok());
    EXPECT_FALSE(region.value().reused());

    EXPECT_EQ(mode_of(path()), REGION_FILE_MODE);
    EXPECT_EQ(std::filesystem::file_size(path()), 128U + (3U * 8U));
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    const RegionHeader& region_header =
        shared_at<RegionHeader>(seen.memory.bytes(), 0);
    EXPECT_EQ(region_header.kind, to_raw(RegionKind::PROC));
    EXPECT_EQ(region_header.owner_index, 1U);
    EXPECT_EQ(region_header.queue_id, NO_QUEUE_ID);
    const ProcHeader& proc =
        shared_at<ProcHeader>(seen.memory.bytes(), sizeof(RegionHeader));
    EXPECT_EQ(proc.pid, static_cast<std::uint32_t>(::getpid()));
    EXPECT_EQ(proc.state, to_raw(ProcessState::STARTING));
    EXPECT_EQ(proc.heartbeat, 0U);
    EXPECT_EQ(proc.heartbeat_mono_ns, 0);
    EXPECT_EQ(proc.cycle_seq, 0U);
}

// Conformance test 10, second part: a second process with the same name is
// refused, whether the first created or reused the region.
TEST_F(ProcRegion, Conformance10SecondAttachWithTheSameNameIsRefused) {
    Result<OwnProcRegion> first = attach();
    ASSERT_TRUE(first.ok());
    const auto inode = inode_of(path());

    EXPECT_EQ(attach().status().code(), StatusCode::ALREADY_EXISTS);
    // The region of the first is untouched and still its own.
    EXPECT_EQ(inode_of(path()), inode);
    first.value().set_state(ProcessState::RUNNING);

    // Once the first is gone the name is free again.
    first = Result<OwnProcRegion>(OwnProcRegion());
    const Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    EXPECT_TRUE(second.value().reused());
    EXPECT_EQ(attach().status().code(), StatusCode::ALREADY_EXISTS);
}

TEST_F(ProcRegion, ReuseKeepsTheRegionAndStartsAgainInStateStarting) {
    {
        Result<OwnProcRegion> first = attach();
        ASSERT_TRUE(first.ok());
        first.value().set_state(ProcessState::RUNNING);
        first.value().heartbeat(START_NS);
        first.value().heartbeat(START_NS + 1);
    }
    const auto inode = inode_of(path());

    const Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    EXPECT_TRUE(second.value().reused());
    EXPECT_EQ(inode_of(path()), inode);
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    const ProcHeader& proc =
        shared_at<ProcHeader>(seen.memory.bytes(), sizeof(RegionHeader));
    EXPECT_EQ(proc.state, to_raw(ProcessState::STARTING));
    // The heartbeat counter goes on from where it was.
    EXPECT_EQ(proc.heartbeat, 2U);
    EXPECT_EQ(proc.heartbeat_mono_ns, START_NS + 1);
}

// Conformance test 10, first part: a region left unfinished or unusable
// under its real name by the same user is rebuilt.
TEST_F(ProcRegion, Conformance10OwnUnusableRegionIsRebuilt) {
    {
        const Result<OwnProcRegion> first = attach();
        ASSERT_TRUE(first.ok());
    }
    {
        const OpenedRegion seen = open();
        ASSERT_TRUE(seen.memory.valid());
        store_shared(shared_at<RegionHeader>(seen.memory.bytes(), 0).ready, 0U,
                     std::memory_order_release);
    }
    {
        const Result<OwnProcRegion> second = attach();
        ASSERT_TRUE(second.ok());
        EXPECT_FALSE(second.value().reused());
        const OpenedRegion seen = open();  // ready again
        EXPECT_TRUE(seen.memory.valid());
    }

    // A file of the wrong size, and one of another generation.
    ASSERT_EQ(::truncate(path().c_str(), 64), 0);
    {
        const Result<OwnProcRegion> third = attach();
        ASSERT_TRUE(third.ok());
        EXPECT_FALSE(third.value().reused());
        EXPECT_EQ(std::filesystem::file_size(path()), 152U);
    }
    ProcRegionParameters next = parameters();
    next.generation += 1;
    const Result<OwnProcRegion> fourth = attach(next);
    ASSERT_TRUE(fourth.ok());
    EXPECT_FALSE(fourth.value().reused());
}

// Conformance test 10, first part: temporary files of a process killed
// while it created the region do not stop the next attach, and are removed.
TEST_F(ProcRegion, Conformance10AttachesAfterAnInterruptedCreation) {
    const std::filesystem::path stale = base() / ".tmp.proc.io.999999";
    touch(stale);
    const Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    EXPECT_FALSE(region.value().reused());
    EXPECT_FALSE(std::filesystem::exists(stale));
}

TEST_F(ProcRegion, EntryOfAnotherUserIsLeftAndAttachFails) {
    {
        const Result<OwnProcRegion> first = attach();
        ASSERT_TRUE(first.ok());
    }
    const auto inode = inode_of(path());
    // The header says the process runs as another user than the one that
    // created the file.
    ProcRegionParameters wanted = parameters();
    wanted.uid = other_uid();
    EXPECT_EQ(attach(wanted).status().code(), StatusCode::PERMISSION_DENIED);
    EXPECT_EQ(inode_of(path()), inode);
}

TEST_F(ProcRegion, SymlinkOfTheSameUserIsReplacedNotFollowed) {
    const std::filesystem::path target = root() / "target";
    touch(target);
    std::filesystem::create_symlink(target, path());

    const Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    EXPECT_FALSE(std::filesystem::is_symlink(path()));
    EXPECT_EQ(std::filesystem::file_size(target), 0U);
}

TEST_F(ProcRegion, DirectoryUnderTheRegionNameFailsTheAttach) {
    std::filesystem::create_directory(path());
    EXPECT_EQ(attach().status().code(), StatusCode::DATA_CORRUPT);
}

// Section 10.1, rule by rule, with the times given so that the limits are
// exact.
TEST_F(ProcRegion, ProbeAppliesTheLivenessRulesInOrder) {
    ProcProbe probe;
    EXPECT_EQ(observe(probe, START_NS), DownReason::REGION_MISSING);

    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    // Attached but not yet running.
    EXPECT_EQ(observe(probe, START_NS), DownReason::NOT_RUNNING);

    // RUNNING with a heartbeat that was never written.
    region.value().set_state(ProcessState::RUNNING);
    EXPECT_EQ(observe(probe, START_NS), DownReason::HEARTBEAT_STALE);

    region.value().heartbeat(START_NS);
    EXPECT_EQ(observe(probe, START_NS), DownReason::NONE);
    // Exactly the timeout old is not yet older than the timeout.
    EXPECT_EQ(observe(probe, START_NS + TIMEOUT_NS), DownReason::NONE);
    EXPECT_EQ(observe(probe, START_NS + TIMEOUT_NS + 1),
              DownReason::HEARTBEAT_STALE);
    // A heartbeat written after the checker read its clock is fresh, up to
    // the timeout ahead of the checker's clock.
    EXPECT_EQ(observe(probe, START_NS - 1), DownReason::NONE);
    EXPECT_EQ(observe(probe, START_NS - TIMEOUT_NS), DownReason::NONE);
    // Further ahead, for a reader whose clock reads the same again: not
    // delayed, so the time comes from a corrupt region or another clock.
    EXPECT_EQ(observe(probe, START_NS - TIMEOUT_NS - 1,
                      &clock_at<START_NS - TIMEOUT_NS - 1>),
              DownReason::HEARTBEAT_STALE);

    region.value().heartbeat(START_NS + TIMEOUT_NS + 1);
    EXPECT_EQ(observe(probe, START_NS + TIMEOUT_NS + 1), DownReason::NONE);

    // Conformance test 6: a clean stop is seen at once, whatever the
    // heartbeat.
    region.value().set_state(ProcessState::STOPPING);
    EXPECT_EQ(observe(probe, START_NS + TIMEOUT_NS + 1),
              DownReason::NOT_RUNNING);
}

// A region whose mapping is refused (section 3.3) is missing, as one that
// is absent, and the probe tells why; once it can be mapped it is judged
// again, and nothing is refused (D-271).
TEST_F(ProcRegion, ARefusedRegionIsMissingAndTheProbeSaysWhy) {
    ProcProbe probe;
    // An absent region is missing too, and not refused.
    EXPECT_EQ(observe(probe, START_NS), DownReason::REGION_MISSING);
    EXPECT_EQ(probe.refused_errno(), 0);

    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);
    region.value().heartbeat(START_NS);
    {
        const scada::tag::testing::DescriptorsUsedUp used_up;
        ASSERT_TRUE(used_up.used_up());
        EXPECT_EQ(observe(probe, START_NS), DownReason::REGION_MISSING);
        EXPECT_EQ(probe.refused_errno(), EMFILE);
    }
    EXPECT_EQ(observe(probe, START_NS), DownReason::NONE);
    EXPECT_EQ(probe.refused_errno(), 0);

    // Refused, then gone: missing, and no refusal is left (the C++ review
    // of PR 355). A second probe has the region still to map.
    ProcProbe later;
    {
        const scada::tag::testing::DescriptorsUsedUp used_up;
        ASSERT_TRUE(used_up.used_up());
        EXPECT_EQ(observe(later, START_NS), DownReason::REGION_MISSING);
        ASSERT_EQ(later.refused_errno(), EMFILE);
        std::filesystem::remove(path());
        EXPECT_EQ(observe(later, START_NS), DownReason::REGION_MISSING);
        EXPECT_EQ(later.refused_errno(), 0);
    }
}

// #118: a reader that read its clock and was then delayed longer than the
// timeout, while the owner went on beating, sees a heartbeat more than the
// timeout ahead of its clock. That heartbeat is fresh: the second reading
// of the clock, taken after the heartbeat was read, shows it.
TEST_F(ProcRegion, AHeartbeatAheadOfADelayedReadersClockIsFresh) {
    ProcProbe probe;
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);
    constexpr std::int64_t BEAT = START_NS + TIMEOUT_NS + 1;
    region.value().heartbeat(BEAT);

    // The clock read again just after the heartbeat was written.
    EXPECT_EQ(observe(probe, START_NS, &clock_at<BEAT>), DownReason::NONE);
    // Delayed again after reading the heartbeat: it is still fresh at the
    // first reading, so its age at the second does not count.
    EXPECT_EQ(
        observe(probe, START_NS, &clock_at<BEAT + (LATER_NS * TIMEOUT_NS)>),
        DownReason::NONE);
    // The same through proc_liveness, which the read overlay, post and
    // scada_proc_status use.
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    EXPECT_EQ(proc_liveness(seen.memory.bytes(), TIMEOUT_MS, START_NS,
                            &clock_at<BEAT>),
              DownReason::NONE);
}

// The second reading is for a heartbeat ahead only. Applied to one behind
// `now` (fresh at `now`), it would judge its age at a later time and make
// a reader delayed after reading the heartbeat see a live process down: the
// false down #118 removes, in the other direction.
TEST_F(ProcRegion, AHeartbeatBehindTheClockIsNotJudgedAgainstASecondReading) {
    ProcProbe probe;
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);
    region.value().heartbeat(START_NS);

    constexpr std::int64_t NOW = START_NS + (TIMEOUT_NS / 2);
    constexpr std::int64_t MUCH_LATER = NOW + (LATER_NS * TIMEOUT_NS);
    EXPECT_EQ(observe(probe, NOW, &clock_at<MUCH_LATER>), DownReason::NONE);
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    EXPECT_EQ(proc_liveness(seen.memory.bytes(), TIMEOUT_MS, NOW,
                            &clock_at<MUCH_LATER>),
              DownReason::NONE);
}

// The second reading does not keep a corrupt or foreign heartbeat time
// alive: one still more than the timeout ahead of it is stale.
TEST_F(ProcRegion, AHeartbeatStillAheadOfTheSecondReadingIsStale) {
    ProcProbe probe;
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);
    constexpr std::int64_t BEAT = START_NS + (3 * TIMEOUT_NS);
    region.value().heartbeat(BEAT);

    EXPECT_EQ(observe(probe, START_NS, &clock_at<START_NS + TIMEOUT_NS>),
              DownReason::HEARTBEAT_STALE);
    // Exactly the timeout ahead of the second reading is not further ahead.
    EXPECT_EQ(observe(probe, START_NS, &clock_at<BEAT - TIMEOUT_NS>),
              DownReason::NONE);
    EXPECT_EQ(observe(probe, START_NS, &clock_at<BEAT - TIMEOUT_NS - 1>),
              DownReason::HEARTBEAT_STALE);
    // A clock that went back is no reason to call the process alive.
    EXPECT_EQ(observe(probe, START_NS, &clock_at<START_NS - 1>),
              DownReason::HEARTBEAT_STALE);
}

// A restarting process writes its own process id into the region its
// previous life left, whatever id that life left there. The store is
// store_shared (#118: `pid` is A); no test here can show a plain store:
// the thread sanitizer tracks addresses, and the owner and a reader map
// the region at different ones.
TEST_F(ProcRegion, AReusedRegionTakesTheProcessId) {
    {
        Result<OwnProcRegion> first = attach();
        ASSERT_TRUE(first.ok());
        first.value().set_state(ProcessState::RUNNING);
    }
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    auto& header =
        shared_at<ProcHeader>(seen.memory.bytes(), sizeof(RegionHeader));
    // Another process id than this one's: a previous life's.
    const auto own_pid = static_cast<std::uint32_t>(::getpid());
    store_shared(header.pid, own_pid + 1U, std::memory_order_relaxed);

    Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    ASSERT_TRUE(second.value().reused());
    const std::optional<ProcFields> fields =
        read_proc_fields(seen.memory.bytes());
    ASSERT_TRUE(fields.has_value());
    EXPECT_EQ(fields.value_or(ProcFields{}).pid, own_pid);
}

TEST_F(ProcRegion, ProbeToleratesNonsenseInTheHeartbeatTime) {
    ProcProbe probe;
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);

    region.value().heartbeat(std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(observe(probe, std::numeric_limits<std::int64_t>::max()),
              DownReason::HEARTBEAT_STALE);
    // A heartbeat time far in the future, from a corrupt region or another
    // clock, does not keep the process alive.
    region.value().heartbeat(std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(observe(probe, START_NS), DownReason::HEARTBEAT_STALE);
    EXPECT_EQ(observe(probe, std::numeric_limits<std::int64_t>::min()),
              DownReason::HEARTBEAT_STALE);

    // A state that is no enumerator is not RUNNING.
    const OpenedRegion seen = open();
    ASSERT_TRUE(seen.memory.valid());
    region.value().heartbeat(START_NS);
    store_shared(
        shared_at<ProcHeader>(seen.memory.bytes(), sizeof(RegionHeader)).state,
        NO_STATE, std::memory_order_release);
    EXPECT_EQ(observe(probe, START_NS), DownReason::NOT_RUNNING);
}

TEST_F(ProcRegion, ProbeFollowsARegionThatIsRemovedAndCreatedAgain) {
    ProcProbe probe;
    {
        Result<OwnProcRegion> region = attach();
        ASSERT_TRUE(region.ok());
        region.value().set_state(ProcessState::RUNNING);
        region.value().heartbeat(START_NS);
        EXPECT_EQ(observe(probe, START_NS), DownReason::NONE);
    }
    ASSERT_EQ(::unlink(path().c_str()), 0);
    EXPECT_EQ(observe(probe, START_NS), DownReason::REGION_MISSING);

    // A new file under the name: the probe must not look at the old
    // mapping, whose heartbeat is fresh.
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    EXPECT_FALSE(region.value().reused());
    EXPECT_EQ(observe(probe, START_NS), DownReason::NOT_RUNNING);
    region.value().set_state(ProcessState::RUNNING);
    region.value().heartbeat(START_NS);
    EXPECT_EQ(observe(probe, START_NS), DownReason::NONE);
}

TEST_F(ProcRegion, ProbeTreatsAnUnusableRegionAsMissing) {
    ProcProbe probe;
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().set_state(ProcessState::RUNNING);
    region.value().heartbeat(START_NS);
    EXPECT_EQ(observe(probe, START_NS), DownReason::NONE);

    // The header of the generation names another user for the process.
    ProcRegionParameters wanted = parameters();
    wanted.uid = other_uid();
    ProcProbe strict;
    EXPECT_EQ(strict.observe(directory(), wanted, TIMEOUT_MS, START_NS),
              DownReason::REGION_MISSING);

    // The owner made its file larger: the size no longer matches, and the
    // mapping the probe holds is dropped (contract, section 3.3).
    ASSERT_EQ(::truncate(path().c_str(), OTHER_SIZE), 0);
    EXPECT_EQ(observe(probe, START_NS), DownReason::REGION_MISSING);
}

// Issue #42, point 4 (D-36): the process records its own late heartbeats,
// so that a moment in which readers saw it down can be traced although no
// check of scada-tagd fell into it.
class LateHeartbeat : public ProcRegion {
protected:
    // The region attached and RUNNING, with the first heartbeat at
    // START_NS and late heartbeats counted against TIMEOUT_MS.
    [[nodiscard]] Result<OwnProcRegion> running() {
        Result<OwnProcRegion> region = attach();
        if (region.ok()) {
            region.value().count_late_after(TIMEOUT_MS);
            region.value().first_heartbeat(START_NS);
            region.value().set_state(ProcessState::RUNNING);
        }
        return region;
    }

    // What a watching process reads from the region.
    [[nodiscard]] LateBeats seen() {
        const OpenedRegion region = open();
        const std::optional<LateBeats> beats =
            late_beats_of(region.memory.bytes());
        EXPECT_TRUE(beats.has_value());
        return beats.value_or(LateBeats{});
    }

    [[nodiscard]] ProcHeader copy() {
        const OpenedRegion region = open();
        return shared_at<ProcHeader>(region.memory.bytes(),
                                     sizeof(RegionHeader));
    }
};

TEST_F(LateHeartbeat, AGapStrictlyLongerThanTheTimeoutIsCounted) {
    Result<OwnProcRegion> region = running();
    ASSERT_TRUE(region.ok());
    EXPECT_EQ(seen().count, 0U);

    // Exactly the timeout: no reader saw the process down (proc_liveness).
    region.value().heartbeat(START_NS + TIMEOUT_NS);
    EXPECT_EQ(seen().count, 0U);
    EXPECT_EQ(seen().longest_gap_ns, TIMEOUT_NS);
    EXPECT_EQ(seen().last_late_mono_ns, 0);

    const std::int64_t late = START_NS + TIMEOUT_NS + TIMEOUT_NS + 1;
    region.value().heartbeat(late);
    EXPECT_EQ(seen().count, 1U);
    EXPECT_EQ(seen().longest_gap_ns, TIMEOUT_NS + 1);
    EXPECT_EQ(seen().last_late_mono_ns, late);

    // A short gap after it changes neither the count nor the longest gap.
    region.value().heartbeat(late + 1);
    EXPECT_EQ(seen().count, 1U);
    EXPECT_EQ(seen().longest_gap_ns, TIMEOUT_NS + 1);
    EXPECT_EQ(seen().last_late_mono_ns, late);

    // The probe of scada-tagd reads the same figures.
    ProcProbe probe;
    EXPECT_EQ(observe(probe, late + 1), DownReason::NONE);
    const std::optional<LateBeats> beats = probe.late_beats();
    ASSERT_TRUE(beats.has_value());
    EXPECT_EQ(beats.value_or(LateBeats{}).count, 1U);
}

TEST_F(LateHeartbeat, NoTimeoutCountsNoLateHeartbeat) {
    Result<OwnProcRegion> region = attach();
    ASSERT_TRUE(region.ok());
    region.value().first_heartbeat(START_NS);
    region.value().heartbeat(START_NS + (4 * TIMEOUT_NS));
    EXPECT_EQ(seen().count, 0U);
    EXPECT_EQ(seen().longest_gap_ns, 4 * TIMEOUT_NS);
}

TEST_F(LateHeartbeat, ATimeThatIsNotNewerIsNeitherPublishedNorCounted) {
    Result<OwnProcRegion> region = running();
    ASSERT_TRUE(region.ok());
    region.value().heartbeat(START_NS + LATER_NS);
    region.value().heartbeat(START_NS + EARLIER_NS);
    region.value().heartbeat(START_NS + LATER_NS);
    const ProcHeader proc = copy();
    EXPECT_EQ(proc.heartbeat_mono_ns, START_NS + LATER_NS);
    // Every call counts as a heartbeat, published or not.
    EXPECT_EQ(proc.heartbeat, 4U);
    EXPECT_EQ(proc.longest_gap_ns, LATER_NS);
    EXPECT_EQ(proc.late_beats, 0U);
}

TEST_F(LateHeartbeat, TheFirstHeartbeatAfterAttachIsNotMeasured) {
    const std::int64_t late = START_NS + TIMEOUT_NS + 1;
    {
        Result<OwnProcRegion> first = running();
        ASSERT_TRUE(first.ok());
        first.value().heartbeat(late);
        EXPECT_EQ(seen().count, 1U);
    }
    // The next life starts long after: the restart is not a late
    // heartbeat, and the figures of the reused region are kept.
    Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    ASSERT_TRUE(second.value().reused());
    second.value().count_late_after(TIMEOUT_MS);
    const std::int64_t restart = late + (100 * TIMEOUT_NS);
    second.value().first_heartbeat(restart);
    second.value().heartbeat(restart + 1);
    EXPECT_EQ(seen().count, 1U);
    EXPECT_EQ(seen().longest_gap_ns, TIMEOUT_NS + 1);
    EXPECT_EQ(seen().last_late_mono_ns, late);
}

TEST_F(LateHeartbeat, AFirstHeartbeatReplacesATimeAheadOfIt) {
    {
        Result<OwnProcRegion> first = running();
        ASSERT_TRUE(first.ok());
        first.value().heartbeat(START_NS + (LATER_NS * TIMEOUT_NS));
    }
    // A previous life left a time ahead of this one's clock: it must not
    // hold back the heartbeats of this life.
    Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    second.value().first_heartbeat(START_NS + 1);
    second.value().heartbeat(START_NS + 2);
    EXPECT_EQ(copy().heartbeat_mono_ns, START_NS + 2);
}

// Contract 13.2: scada_tag_heartbeat is safe from any thread. Before
// D-36 a count could be lost and an older time could overwrite a newer one,
// which shows a live process down to readers.
//
// This test needs at least two CPUs to fail with the old writer: on one
// CPU the threads rarely interleave inside a heartbeat (issue #61, D-47).
// That a time not newer is never published is tested on one thread by
// ATimeThatIsNotNewerIsNeitherPublishedNorCounted, whatever the CPUs; that
// no count is lost rests on the read-modify-write `fetch_add`, which only
// this test exercises. The pipeline's runners have four CPUs.
TEST_F(LateHeartbeat, HeartbeatsFromSeveralThreadsLoseNoCountAndNeverGoBack) {
    Result<OwnProcRegion> region = running();
    ASSERT_TRUE(region.ok());
    constexpr int THREADS = 4;
    constexpr int BEATS = 20'000;
    // Each heartbeat takes the next time; the threads publish in any order.
    std::atomic<std::int64_t> clock{START_NS};
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int i = 0; i < THREADS; ++i) {
        threads.emplace_back([&] {
            for (int beat = 0; beat < BEATS; ++beat) {
                region.value().heartbeat(clock.fetch_add(1) + 1);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    const ProcHeader proc = copy();
    EXPECT_EQ(proc.heartbeat, 1U + (std::uint64_t{THREADS} * BEATS));
    EXPECT_EQ(proc.heartbeat_mono_ns, clock.load());
    EXPECT_EQ(proc.late_beats, 0U);
}

// Issue #61 (D-47): `starts` counts the lives that reached RUNNING, is kept
// on a reused region, and is read only while the state is RUNNING.
TEST_F(LateHeartbeat, StartsCountsLivesAndIsReadOnlyWhileRunning) {
    {
        Result<OwnProcRegion> first = attach();
        ASSERT_TRUE(first.ok());
        const OpenedRegion region = open();
        EXPECT_FALSE(starts_of(region.memory.bytes()).has_value());
        first.value().count_start();
        // Counted, but not RUNNING yet: a reader does not take it.
        EXPECT_FALSE(starts_of(region.memory.bytes()).has_value());
        first.value().set_state(ProcessState::RUNNING);
        EXPECT_EQ(starts_of(region.memory.bytes()),
                  std::optional<std::uint32_t>{1U});
    }
    Result<OwnProcRegion> second = attach();
    ASSERT_TRUE(second.ok());
    ASSERT_TRUE(second.value().reused());
    second.value().count_start();
    second.value().set_state(ProcessState::RUNNING);
    EXPECT_EQ(copy().starts, 2U);

    ProcProbe probe;
    EXPECT_FALSE(probe.starts().has_value());
    // Mapped by observe, whatever it finds of the heartbeat.
    static_cast<void>(observe(probe, START_NS));
    EXPECT_EQ(probe.starts(), std::optional<std::uint32_t>{2U});
}

TEST_F(LateHeartbeat, ARegionTooSmallHasNoStarts) {
    // Only the region header, without the ProcHeader after it.
    std::array<std::byte, sizeof(RegionHeader)> small{};
    EXPECT_FALSE(starts_of(small).has_value());
}

}  // namespace
