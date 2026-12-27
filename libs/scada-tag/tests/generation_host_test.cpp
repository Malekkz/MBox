// Unit tests for the side of scada-tagd in the tag database: generations,
// reuse, liveness and the sweep of the generation directory (contract,
// sections 3, 10.1 and 11.1). Other processes are stood in for by their
// `proc` regions, attached through the same code a process will use.

#include "scada/tag/generation_host.h"

#include "layout.h"
#include "lock_holders.h"
#include "proc_region.h"
#include "region_file.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/liveness.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::Fd;
using scada::MapAccess;
using scada::MappedRegion;
using scada::Result;
using scada::StatusCode;
using scada::tag::testing::base_lock_refused;
using scada::tag::testing::GROUP_WRITABLE_BASE_MODE;
using scada::tag::testing::inode_of;
using scada::tag::testing::mode_of;
using scada::tag::testing::names_in;
using scada::tag::testing::open_directory;
using scada::tag::testing::open_file;
using scada::tag::testing::touch;
using scada::tag::testing::UMASK_077;

constexpr std::uint32_t IO_TIMEOUT_MS = 500;
constexpr std::int64_t IO_TIMEOUT_NS = 500'000'000;
// Any time on the monotonic clock.
constexpr std::int64_t START_NS = 2'000'000'000'000;
// Generation numbers of directories a test leaves behind.
constexpr std::uint64_t LEFT_EMPTY = 5;
constexpr std::uint64_t LEFT_HALF_BUILT = 7;
constexpr std::uint64_t LEFT_DANGLING = 9;
// Queues that make a tag set too large for any file system: 64 queues of
// 2^31 event records of 256 bytes are 2^45 bytes, 32 TiB.
constexpr int HUGE_QUEUES = 64;
// A file size limit below the size of any header.
constexpr rlim_t TINY_FILE_LIMIT = 64;

class Host : public scada::tag::testing::TempDatabase {
protected:
    // scada-tagd, a process `io` with one owner and one tag, and a process
    // `web` without tags that the header gives to another user. In name
    // order: io 0, tagd 1, web 2.
    [[nodiscard]] static TagSet tag_set() {
        TagSet set;
        set.processes = {
            {.name = "tagd", .uid = uid()},
            {.name = "io", .uid = uid(), .heartbeat_timeout_ms = IO_TIMEOUT_MS},
            {.name = "web", .uid = other_uid()},
        };
        set.owners = {{.name = "io",
                       .process = "io",
                       .change_ring_capacity = MIN_CHANGE_RING_CAPACITY}};
        set.queues = {
            {.name = "events.io", .producer = "io", .consumer = "web"}};
        set.tags = {
            {.name = "plant.level", .owner = "io"},
            {.name = "plant.label", .owner = "io", .type = TagType::STRING}};
        return set;
    }

    // `set` with more queues than the file system has room for.
    [[nodiscard]] static TagSet too_big(TagSet set) {
        for (int i = 0; i < HUGE_QUEUES; ++i) {
            set.queues.push_back({.name = "events.big" + std::to_string(i),
                                  .producer = "io",
                                  .consumer = "web",
                                  .capacity = MAX_QUEUE_CAPACITY});
        }
        return set;
    }

    // Whether `host` still runs generation 1, alone and current, after a
    // failed change (decision D-228).
    [[nodiscard]] ::testing::AssertionResult unchanged(
        const GenerationHost& host) const {
        if (host.generation() != 1U || current_target() != "gen-1" ||
            names_in(base()) != std::vector<std::string>{"current", "gen-1"} ||
            state_of(map_header(1)) != to_raw(GenerationState::RUNNING)) {
            return ::testing::AssertionFailure()
                   << "generation " << host.generation() << ", current "
                   << current_target();
        }
        return ::testing::AssertionSuccess();
    }

    // Decision D-228: the tag set of a change while the host runs; it adds
    // a tag, so the header differs.
    [[nodiscard]] static TagSet changed_tag_set() {
        TagSet set = tag_set();
        set.tags.push_back({.name = "plant.flow", .owner = "io"});
        return set;
    }

    [[nodiscard]] Result<GenerationHost> start(const TagSet& set = tag_set()) {
        detail_.clear();
        return GenerationHost::start(
            set,
            {.base_dir = base().string(),
             .tagd_uid = uid(),
             .retain_dir = {},
             .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS},
            detail_);
    }

    // Starts and expects success; null otherwise.
    [[nodiscard]] std::unique_ptr<GenerationHost> started(
        const TagSet& set = tag_set()) {
        Result<GenerationHost> host = start(set);
        EXPECT_TRUE(host.ok()) << host.status().message() << ": " << detail_;
        if (!host.ok()) {
            return nullptr;
        }
        return std::make_unique<GenerationHost>(std::move(host).value());
    }

    [[nodiscard]] const std::string& detail() const { return detail_; }

    [[nodiscard]] std::filesystem::path generation_dir(
        std::uint64_t generation) const {
        return base() / generation_dir_name(generation);
    }

    [[nodiscard]] std::string current_target() const {
        std::error_code error;
        return std::filesystem::read_symlink(base() / "current", error)
            .string();
    }

    // Attaches the `proc` region of the process `io` in `generation`, as
    // that process would.
    [[nodiscard]] OwnProcRegion attach_io(std::uint64_t generation) {
        const Fd directory = open_directory(generation_dir(generation));
        ProcRegionParameters wanted;
        wanted.process = "io";
        wanted.process_index = 0;
        wanted.generation = generation;
        wanted.queue_count = 1;
        wanted.uid = uid();
        std::string why;
        Result<OwnProcRegion> region =
            OwnProcRegion::attach(directory.get(), wanted, why);
        EXPECT_TRUE(region.ok()) << why;
        return region.ok() ? std::move(region).value() : OwnProcRegion();
    }

    // Ends the life `peer` and starts `lives` lives of `io` in generation
    // 1 after it, as attach does, each at `now`; returns the last.
    [[nodiscard]] OwnProcRegion restart_io(OwnProcRegion peer, int lives,
                                           std::int64_t now) {
        for (int life = 0; life < lives; ++life) {
            peer = OwnProcRegion();
            peer = attach_io(1);
            if (!peer.valid()) {
                return peer;
            }
            peer.count_start();
            peer.first_heartbeat(now);
            peer.set_state(ProcessState::RUNNING);
        }
        return peer;
    }

    // The header of `generation`, mapped read-write as scada-tagd has it.
    [[nodiscard]] MappedRegion map_header(std::uint64_t generation) const {
        const std::filesystem::path path =
            generation_dir(generation) / "header";
        const Fd file = open_file(path);
        Result<MappedRegion> memory =
            MappedRegion::map(file.get(), std::filesystem::file_size(path),
                              MapAccess::READ_WRITE);
        EXPECT_TRUE(memory.ok());
        return memory.ok() ? std::move(memory).value() : MappedRegion();
    }

    [[nodiscard]] static std::uint32_t state_of(const MappedRegion& header) {
        return load_shared(
            shared_at<GlobalHeader>(header.bytes(), sizeof(RegionHeader)).state,
            std::memory_order_acquire);
    }

    // Attaches the process `io` in `generation`, RUNNING, with a heartbeat
    // taken at `beat_ns`.
    [[nodiscard]] OwnProcRegion running_io(std::uint64_t generation,
                                           std::int64_t beat_ns) {
        OwnProcRegion region = attach_io(generation);
        if (region.valid()) {
            region.set_state(ProcessState::RUNNING);
            region.heartbeat(beat_ns);
        }
        return region;
    }

    // Starts on the tag set of the fixture, changes the 32-bit field at
    // `offset` of the header to 3, and starts again. Expects that the
    // second start does not reuse the generation and gives `note` as the
    // reason.
    void expect_not_reused_after(std::size_t offset, std::string_view note) {
        { const std::unique_ptr<GenerationHost> first = started(); }
        const MappedRegion header = map_header(1);
        if (!header.valid()) {
            return;
        }
        store_shared(shared_at<std::uint32_t>(header.bytes(), offset),
                     CHANGED_FIELD, std::memory_order_release);
        const std::unique_ptr<GenerationHost> host = started();
        if (host == nullptr) {
            return;
        }
        EXPECT_FALSE(host->reused());
        EXPECT_EQ(host->generation(), 2U);
        EXPECT_EQ(current_target(), "gen-2");
        ASSERT_FALSE(host->notes().empty());
        EXPECT_EQ(host->notes().front(),
                  "gen-1 is not reused: " + std::string(note));
    }

    // Gives the header of `generation` the layout version `version`.
    void set_layout_version(std::uint64_t generation, std::uint32_t version) {
        const MappedRegion header = map_header(generation);
        ASSERT_TRUE(header.valid());
        shared_at<RegionHeader>(header.bytes(), 0).layout_version = version;
    }

    // gen-1, its header given layout version `version`, is not reused by
    // the next start, which builds gen-2 and makes it current and RUNNING
    // (section 11.1, step 2).
    [[nodiscard]] ::testing::AssertionResult rebuilt_over_layout(
        std::uint32_t version) {
        { const std::unique_ptr<GenerationHost> first = started(); }
        {
            const MappedRegion header = map_header(1);
            if (!header.valid()) {
                return ::testing::AssertionFailure() << "no gen-1 header";
            }
            shared_at<RegionHeader>(header.bytes(), 0).layout_version = version;
        }
        const std::unique_ptr<GenerationHost> host = started();
        if (host == nullptr) {
            return ::testing::AssertionFailure() << "the second start failed";
        }
        const bool rebuilt =
            !host->reused() && host->generation() == 2U &&
            current_target() == "gen-2" &&
            state_of(map_header(2)) == to_raw(GenerationState::RUNNING);
        if (!rebuilt || host->notes().empty() ||
            !host->notes().front().starts_with("gen-1 is not reused: ")) {
            return ::testing::AssertionFailure()
                   << "generation " << host->generation() << ", current "
                   << current_target() << ", first note: "
                   << (host->notes().empty() ? "none" : host->notes().front());
        }
        return ::testing::AssertionSuccess();
    }

    // The `down` field of every entry of the process table of `header`.
    [[nodiscard]] static std::vector<std::uint32_t> down_flags(
        const MappedRegion& header) {
        const GlobalHeader& global =
            shared_at<GlobalHeader>(header.bytes(), sizeof(RegionHeader));
        std::vector<std::uint32_t> flags;
        for (std::size_t i = 0; i < global.process_count; ++i) {
            flags.push_back(load_shared(
                shared_at<ProcessEntry>(
                    header.bytes(),
                    global.process_table_offset + (i * sizeof(ProcessEntry)))
                    .down,
                std::memory_order_acquire));
        }
        return flags;
    }

    // The names of what `report` says was removed, sorted. An entry that
    // could not be removed is a failed expectation.
    [[nodiscard]] static std::vector<std::string> removed_by(
        const CheckReport& report) {
        std::vector<std::string> names;
        names.reserve(report.swept.size());
        for (const SweptEntry& entry : report.swept) {
            EXPECT_TRUE(entry.removed) << entry.name;
            names.push_back(entry.name);
        }
        std::ranges::sort(names);
        return names;
    }

    // What `expect_not_reused_after` writes: RETIRING where the state is,
    // and a change anywhere else.
    static constexpr std::uint32_t CHANGED_FIELD = 3;

    // The process names of `changes`, each with its reason.
    [[nodiscard]] static std::vector<std::pair<std::string, DownReason>>
    changes_of(const CheckReport& report) {
        std::vector<std::pair<std::string, DownReason>> list;
        list.reserve(report.changes.size());
        for (const ProcessChange& change : report.changes) {
            list.emplace_back(change.process, change.reason);
        }
        return list;
    }

    using Changes = std::vector<std::pair<std::string, DownReason>>;

private:
    std::string detail_;
};

// Conformance test 11, first part, for what scada-tagd creates: the modes
// of section 3.1 under umask 077.
TEST_F(Host, Conformance11GenerationHasTheModesOfTheContractUnderUmask077) {
    const mode_t previous = ::umask(UMASK_077);
    const std::unique_ptr<GenerationHost> host = started();
    static_cast<void>(::umask(previous));
    ASSERT_NE(host, nullptr);

    EXPECT_EQ(mode_of(base()), BASE_DIR_MODE);
    EXPECT_EQ(mode_of(generation_dir(1)), GENERATION_DIR_MODE);
    EXPECT_EQ(mode_of(generation_dir(1) / "header"), REGION_FILE_MODE);
    EXPECT_EQ(mode_of(generation_dir(1) / "proc.tagd"), REGION_FILE_MODE);
}

TEST_F(Host, FirstStartCreatesGenerationOneAndNothingElse) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->reused());
    EXPECT_EQ(host->generation(), 1U);
    EXPECT_EQ(host->heartbeat_check_ms(), DEFAULT_HEARTBEAT_CHECK_MS);
    EXPECT_EQ(host->heartbeat_timeout_ms(), DEFAULT_HEARTBEAT_TIMEOUT_MS);
    EXPECT_TRUE(host->notes().empty());

    EXPECT_TRUE(std::filesystem::is_symlink(base() / "current"));
    EXPECT_EQ(current_target(), "gen-1");
    // The two regions and the link; no temporary name is left.
    EXPECT_EQ(names_in(base()), (std::vector<std::string>{"current", "gen-1"}));
    EXPECT_EQ(names_in(generation_dir(1)),
              (std::vector<std::string>{"header", "proc.tagd"}));
}

TEST_F(Host, NewHeaderIsReadyRunningAndHoldsTheTagSet) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const MappedRegion header = map_header(1);
    ASSERT_TRUE(header.valid());

    const RegionHeader& region = shared_at<RegionHeader>(header.bytes(), 0);
    EXPECT_EQ(region.magic, REGION_MAGIC);
    EXPECT_EQ(region.kind, to_raw(RegionKind::HEADER));
    EXPECT_EQ(region.generation, 1U);
    EXPECT_EQ(region.size_bytes, header.bytes().size());
    EXPECT_EQ(region.ready, 1U);
    const GlobalHeader& global =
        shared_at<GlobalHeader>(header.bytes(), sizeof(RegionHeader));
    EXPECT_EQ(global.state, to_raw(GenerationState::RUNNING));
    EXPECT_EQ(global.process_count, 3U);
    EXPECT_EQ(global.tag_count, 2U);
    EXPECT_GT(global.created_time_ns, 0);
    std::string why;
    const Result<ConfigHash> hash = config_hash(tag_set(), why);
    ASSERT_TRUE(hash.ok()) << why;
    EXPECT_EQ(global.config_hash, hash.value());
}

TEST_F(Host, OwnProcRegionIsRunningWithAHeartbeat) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const Fd file = open_file(generation_dir(1) / "proc.tagd");
    const Result<MappedRegion> memory = MappedRegion::map(
        file.get(), proc_region_size(1), MapAccess::READ_ONLY);
    ASSERT_TRUE(memory.ok());
    const ProcHeader& proc =
        shared_at<ProcHeader>(memory.value().bytes(), sizeof(RegionHeader));
    // Index 1: `tagd` sorts after `io`.
    EXPECT_EQ(shared_at<RegionHeader>(memory.value().bytes(), 0).owner_index,
              1U);
    EXPECT_EQ(proc.state, to_raw(ProcessState::RUNNING));
    EXPECT_EQ(proc.heartbeat, 1U);
    EXPECT_GT(proc.heartbeat_mono_ns, 0);

    // A time after the first heartbeat, which took the clock: an older one
    // would not be published (contract 10.1).
    const std::int64_t later = proc.heartbeat_mono_ns + 1;
    host->heartbeat(later);
    EXPECT_EQ(proc.heartbeat, 2U);
    EXPECT_EQ(proc.heartbeat_mono_ns, later);

    host->stop();
    EXPECT_EQ(proc.state, to_raw(ProcessState::STOPPING));
}

// Conformance test 20, the part of scada-tagd: a restart with an unchanged
// tag set reuses the generation and touches nothing another process holds.
TEST_F(Host, Conformance20RestartWithTheSameTagSetReusesTheGeneration) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = running_io(1, START_NS);
        ASSERT_TRUE(peer.valid());
        static_cast<void>(first->check(START_NS));
        first->stop();
    }
    const ino_t header_inode = inode_of(generation_dir(1) / "header");
    const ino_t peer_inode = inode_of(generation_dir(1) / "proc.io");

    // The tag set in another order is the same tag set.
    TagSet same = tag_set();
    std::ranges::reverse(same.processes);
    std::ranges::reverse(same.tags);
    const std::unique_ptr<GenerationHost> host = started(same);
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->reused());
    EXPECT_EQ(host->generation(), 1U);
    EXPECT_TRUE(host->notes().empty());
    EXPECT_EQ(names_in(base()), (std::vector<std::string>{"current", "gen-1"}));
    EXPECT_EQ(inode_of(generation_dir(1) / "header"), header_inode);
    EXPECT_EQ(inode_of(generation_dir(1) / "proc.io"), peer_inode);
    EXPECT_EQ(state_of(map_header(1)), to_raw(GenerationState::RUNNING));
}

// The second half of conformance test 20 for scada-tagd: a process that
// kept running through the restart is never reported down.
TEST_F(Host, Conformance20RunningProcessStaysUpAcrossTheRestart) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = running_io(1, START_NS);
        ASSERT_TRUE(peer.valid());
        EXPECT_EQ(changes_of(first->check(START_NS)),
                  (Changes{{"io", DownReason::NONE}}));
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    // The flags are as the first instance left them.
    EXPECT_EQ(host->is_down("io"), false);
    EXPECT_EQ(host->is_down("web"), true);
    EXPECT_TRUE(host->check(START_NS).changes.empty());
    peer.heartbeat(START_NS + 1);
    EXPECT_TRUE(host->check(START_NS + IO_TIMEOUT_NS).changes.empty());
}

// Issue #42, point 4 (D-36): a heartbeat gap longer than the timeout that
// lies between two checks is never seen as down by scada-tagd, but readers
// saw the process down. The process counts it, and the check reports it.
TEST_F(Host, AHeartbeatGapBetweenTwoChecksIsReportedAsLate) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    peer.count_late_after(IO_TIMEOUT_MS);
    peer.first_heartbeat(START_NS);
    peer.set_state(ProcessState::RUNNING);
    EXPECT_TRUE(host->check(START_NS).late.empty());

    // The gap ends before the next check: the check finds a fresh heartbeat.
    const std::int64_t late = START_NS + IO_TIMEOUT_NS + 1;
    peer.heartbeat(late);
    const CheckReport report = host->check(late);
    EXPECT_TRUE(changes_of(report).empty());
    ASSERT_EQ(report.late.size(), 1U);
    EXPECT_EQ(report.late[0].process, "io");
    EXPECT_EQ(report.late[0].added, 1U);
    EXPECT_EQ(report.late[0].total, 1U);
    EXPECT_EQ(report.late[0].longest_gap_ns, IO_TIMEOUT_NS + 1);
    EXPECT_EQ(report.late[0].last_late_mono_ns, late);
    EXPECT_FALSE(report.late[0].baseline);

    // Reported once.
    peer.heartbeat(late + 1);
    EXPECT_TRUE(host->check(late + 1).late.empty());
}

// A scada-tagd that starts finds the count of earlier late heartbeats: it is
// reported once as a baseline, not as new.
TEST_F(Host, LateHeartbeatsFoundAtStartAreABaseline) {
    OwnProcRegion peer;
    const std::int64_t late = START_NS + IO_TIMEOUT_NS + 1;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
        peer.count_late_after(IO_TIMEOUT_MS);
        peer.first_heartbeat(START_NS);
        peer.set_state(ProcessState::RUNNING);
        peer.heartbeat(late);
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const CheckReport report = host->check(late);
    ASSERT_EQ(report.late.size(), 1U);
    EXPECT_TRUE(report.late[0].baseline);
    EXPECT_EQ(report.late[0].added, 1U);
    EXPECT_TRUE(host->check(late).late.empty());
}

// One life of `io` in generation 1 as attach makes it (section 11.2, step
// 6): counted, first heartbeat at `now`, RUNNING. The previous life, if
// any, must have released its region first.
OwnProcRegion start_life(OwnProcRegion region, std::int64_t now) {
    if (region.valid()) {
        region.count_start();
        region.first_heartbeat(now);
        region.set_state(ProcessState::RUNNING);
    }
    return region;
}

// Issue #61 (D-47): a process that restarts into its reused region between
// two checks is never seen down by them. The count of lives reports it.
TEST_F(Host, ARestartBetweenTwoChecksIsReported) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = start_life(attach_io(1), START_NS);
    ASSERT_TRUE(peer.valid());
    // The first sample of a mapping is a baseline.
    const CheckReport first = host->check(START_NS);
    EXPECT_EQ(changes_of(first).size(), 1U);
    EXPECT_TRUE(first.restarts.empty());

    peer = OwnProcRegion();  // the process ends
    peer = start_life(attach_io(1), START_NS + 1);
    ASSERT_TRUE(peer.valid());
    const CheckReport report = host->check(START_NS + 1);
    EXPECT_TRUE(changes_of(report).empty());
    ASSERT_EQ(report.restarts.size(), 1U);
    EXPECT_EQ(report.restarts[0].process, "io");
    EXPECT_EQ(report.restarts[0].added, 1U);
    EXPECT_EQ(report.restarts[0].unseen, 1U);
    EXPECT_EQ(report.restarts[0].total, 2U);

    // Reported once.
    EXPECT_TRUE(host->check(START_NS + 1).restarts.empty());
}

TEST_F(Host, SeveralRestartsBetweenTwoChecksAreCounted) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = start_life(attach_io(1), START_NS);
    ASSERT_TRUE(peer.valid());
    EXPECT_TRUE(host->check(START_NS).restarts.empty());
    peer = restart_io(std::move(peer), 3, START_NS + 1);
    ASSERT_TRUE(peer.valid());
    const CheckReport report = host->check(START_NS + 1);
    ASSERT_EQ(report.restarts.size(), 1U);
    EXPECT_EQ(report.restarts[0].added, 3U);
    EXPECT_EQ(report.restarts[0].unseen, 3U);
    EXPECT_EQ(report.restarts[0].total, 4U);
}

// A restart that a check saw as down and the next as up is one of the lives
// the count reports, but not an unseen one. The count is not sampled while
// the process starts: a life counts itself just before RUNNING.
TEST_F(Host, ARestartSeenAsDownAndUpIsNotUnseen) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = start_life(attach_io(1), START_NS);
    ASSERT_TRUE(peer.valid());
    EXPECT_TRUE(host->check(START_NS).restarts.empty());

    peer = OwnProcRegion();
    peer = attach_io(1);  // STARTING
    ASSERT_TRUE(peer.valid());
    const CheckReport down = host->check(START_NS + 1);
    ASSERT_EQ(changes_of(down).size(), 1U);
    EXPECT_TRUE(down.restarts.empty());

    peer.count_start();
    // A check between the count and RUNNING sees the process down and does
    // not sample the count.
    EXPECT_TRUE(host->check(START_NS + 1).restarts.empty());
    peer.first_heartbeat(START_NS + 2);
    peer.set_state(ProcessState::RUNNING);
    const CheckReport back = host->check(START_NS + 2);
    ASSERT_EQ(changes_of(back).size(), 1U);
    ASSERT_EQ(back.restarts.size(), 1U);
    EXPECT_EQ(back.restarts[0].added, 1U);
    EXPECT_EQ(back.restarts[0].unseen, 0U);
}

// A scada-tagd that starts takes the count it finds as a baseline: the
// lives before it are not reported.
TEST_F(Host, LivesFoundAtStartAreABaseline) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = start_life(attach_io(1), START_NS);
        peer = OwnProcRegion();
        peer = start_life(attach_io(1), START_NS);
        ASSERT_TRUE(peer.valid());
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->check(START_NS).restarts.empty());
    EXPECT_TRUE(host->check(START_NS).restarts.empty());
}

// A life of a library before contract 0.14 does not count itself; the
// count is a lower bound, and an unchanged count reports nothing.
TEST_F(Host, ALifeThatDoesNotCountItselfIsNotReported) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = start_life(attach_io(1), START_NS);
    ASSERT_TRUE(peer.valid());
    EXPECT_TRUE(host->check(START_NS).restarts.empty());
    peer = OwnProcRegion();
    peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    peer.first_heartbeat(START_NS + 1);
    peer.set_state(ProcessState::RUNNING);
    EXPECT_TRUE(host->check(START_NS + 1).restarts.empty());
}

TEST_F(Host, ChangedTagSetCreatesTheNextGenerationAndRetiresTheOld) {
    { const std::unique_ptr<GenerationHost> first = started(); }
    TagSet changed = tag_set();
    changed.tags.push_back({.name = "plant.flow", .owner = "io"});

    const std::unique_ptr<GenerationHost> host = started(changed);
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->reused());
    EXPECT_EQ(host->generation(), 2U);
    EXPECT_EQ(current_target(), "gen-2");
    EXPECT_EQ(host->notes(),
              (std::vector<std::string>{
                  "gen-1 is not reused: header does not have the expected size",
                  "gen-1 is set to RETIRING"}));
    EXPECT_EQ(state_of(map_header(1)), to_raw(GenerationState::RETIRING));
    EXPECT_EQ(state_of(map_header(2)), to_raw(GenerationState::RUNNING));
}

// Section 11.1, step 3: an old generation stays while a process is attached
// to it, and is removed by the next start that builds a generation once the
// process is gone.
TEST_F(Host, OldGenerationIsRemovedOnlyWhenNoProcessIsAttached) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    TagSet changed = tag_set();
    changed.tags.push_back({.name = "plant.flow", .owner = "io"});
    { const std::unique_ptr<GenerationHost> second = started(changed); }
    changed.tags.push_back({.name = "plant.temp", .owner = "io"});
    {
        const std::unique_ptr<GenerationHost> third = started(changed);
        ASSERT_NE(third, nullptr);
        EXPECT_EQ(third->generation(), 3U);
        // gen-1 has the process; gen-2 was `current` until now.
        EXPECT_EQ(names_in(base()), (std::vector<std::string>{
                                        "current", "gen-1", "gen-2", "gen-3"}));
        EXPECT_NE(std::ranges::find(third->notes(),
                                    "gen-1 stays: a process is attached to it"),
                  third->notes().end());
    }

    peer = OwnProcRegion();
    changed.tags.push_back({.name = "plant.valve", .owner = "io"});
    const std::unique_ptr<GenerationHost> host = started(changed);
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(host->generation(), 4U);
    EXPECT_EQ(names_in(base()),
              (std::vector<std::string>{"current", "gen-3", "gen-4"}));
    EXPECT_EQ(current_target(), "gen-4");
    EXPECT_EQ(state_of(map_header(3)), to_raw(GenerationState::RETIRING));
}

TEST_F(Host, EqualSizeButOtherTagSetIsNotReused) {
    { const std::unique_ptr<GenerationHost> first = started(); }
    // Same names and counts, another heartbeat timeout: the header has the
    // same size and another hash.
    TagSet changed = tag_set();
    changed.processes.at(1).heartbeat_timeout_ms += 1;
    const std::unique_ptr<GenerationHost> host = started(changed);
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->reused());
    EXPECT_EQ(host->generation(), 2U);
    ASSERT_FALSE(host->notes().empty());
    EXPECT_EQ(host->notes().front(),
              "gen-1 is not reused: the tag set changed");
}

// Reuse needs more than an equal hash (review of decision D-26): the
// header must be ready, RUNNING and unchanged.
TEST_F(Host, GenerationThatIsNotReadyIsNotReused) {
    expect_not_reused_after(offsetof(RegionHeader, ready),
                            "header is not ready");
}

TEST_F(Host, GenerationThatIsNotRunningIsNotReused) {
    expect_not_reused_after(
        sizeof(RegionHeader) + offsetof(GlobalHeader, state),
        "its state is not RUNNING");
}

TEST_F(Host, GenerationWithADamagedHeaderIsNotReused) {
    // The first name field of the owner table.
    expect_not_reused_after(sizeof(RegionHeader) + sizeof(GlobalHeader),
                            "its header is not the one this tag set builds");
}

// Section 11.1, step 2, and issue #228: a generation of another layout
// version is never reused; the start builds the next one.
TEST_F(Host, GenerationOfAnEarlierLayoutVersionIsNotReused) {
    // Left by the build before an upgrade.
    constexpr std::uint32_t EARLIER = 1;
    static_assert(EARLIER < LAYOUT_VERSION);
    EXPECT_TRUE(rebuilt_over_layout(EARLIER));
}

TEST_F(Host, GenerationOfALaterLayoutVersionIsNotReused) {
    // Left by a newer build before a rollback: an old build meets it.
    EXPECT_TRUE(rebuilt_over_layout(LAYOUT_VERSION + 1));
}

// Issue #234, decision D-300: a process left attached to a generation of
// another layout version (an upgrade or rollback that did not stop every
// service) is reported by every check, and as first seen by the first.
TEST_F(Host, AProcessOnAGenerationOfAnotherLayoutVersionIsReported) {
    constexpr std::uint32_t EARLIER = 1;
    static_assert(EARLIER < LAYOUT_VERSION);
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    set_layout_version(1, EARLIER);
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(host->generation(), 2U);

    const CheckReport report = host->check(scada::monotonic_ns());
    ASSERT_EQ(report.foreign_attached.size(), 1U);
    EXPECT_EQ(report.foreign_attached[0].generation, 1U);
    EXPECT_EQ(report.foreign_attached[0].layout_version, EARLIER);
    EXPECT_EQ(report.foreign_attached[0].process, "io");
    EXPECT_TRUE(report.foreign_attached[0].first_seen);

    const CheckReport again = host->check(scada::monotonic_ns());
    ASSERT_EQ(again.foreign_attached.size(), 1U);
    EXPECT_FALSE(again.foreign_attached[0].first_seen);

    // A second process keeps gen-1 from being removed while io is away.
    touch(generation_dir(1) / "proc.other");
    const Fd other = open_directory(generation_dir(1));
    ASSERT_TRUE(other.valid());
    const Fd other_lock = scada::tag::open_at(
        other.get(), "proc.other", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ASSERT_TRUE(other_lock.valid());
    ASSERT_EQ(::flock(other_lock.get(), LOCK_EX | LOCK_NB), 0);

    // io gone: no longer reported; the other process is, as first seen.
    peer = OwnProcRegion();
    const CheckReport away = host->check(scada::monotonic_ns());
    ASSERT_EQ(away.foreign_attached.size(), 1U);
    EXPECT_EQ(away.foreign_attached[0].process, "other");
    EXPECT_TRUE(away.foreign_attached[0].first_seen);

    // io back: first seen again, so that it is logged again.
    peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    const CheckReport back = host->check(scada::monotonic_ns());
    ASSERT_EQ(back.foreign_attached.size(), 2U);
    EXPECT_EQ(back.foreign_attached[0].process, "io");
    EXPECT_TRUE(back.foreign_attached[0].first_seen);
    EXPECT_FALSE(back.foreign_attached[1].first_seen);
}

// A symbolic link is never followed, neither as a generation directory nor
// as its `header`: only scada-tagd creates entries in the base directory,
// so a link there is damage, not a generation.
TEST_F(Host, ASymlinkedGenerationOrHeaderIsNotFollowed) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    set_layout_version(1, 1);
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(host->check(scada::monotonic_ns()).foreign_attached.size(), 1U);

    // gen-1 moved aside and reached only through a link named gen-7.
    std::filesystem::rename(base() / "gen-1", base() / "aside");
    std::filesystem::create_directory_symlink("aside", base() / "gen-7");
    EXPECT_TRUE(host->check(scada::monotonic_ns()).foreign_attached.empty());

    // A real generation directory whose `header` is a link to that header.
    std::filesystem::remove(base() / "gen-7");
    std::filesystem::rename(base() / "aside", base() / "gen-1");
    std::filesystem::rename(base() / "gen-1" / "header",
                            base() / "gen-1" / "header.real");
    std::filesystem::create_symlink("header.real", base() / "gen-1" / "header");
    EXPECT_TRUE(host->check(scada::monotonic_ns()).foreign_attached.empty());
}

TEST_F(Host, AProcessOnAGenerationOfALaterLayoutVersionIsReported) {
    // A rollback: the older build meets the newer build's process.
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    set_layout_version(1, LAYOUT_VERSION + 1);
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const CheckReport report = host->check(scada::monotonic_ns());
    ASSERT_EQ(report.foreign_attached.size(), 1U);
    EXPECT_EQ(report.foreign_attached[0].layout_version, LAYOUT_VERSION + 1);
}

// Nothing to report: a generation of another layout version without an
// attached process is removed at the start, and a process attached to a
// generation of this layout version is the retire watch's (11.3).
TEST_F(Host, NoProcessOnAGenerationOfAnotherLayoutVersionIsNoReport) {
    { const std::unique_ptr<GenerationHost> first = started(); }
    set_layout_version(1, 1);
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->check(scada::monotonic_ns()).foreign_attached.empty());
}

TEST_F(Host, AProcessOnAnOlderGenerationOfThisLayoutVersionIsNotForeign) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    TagSet changed = tag_set();
    changed.tags.push_back({.name = "plant.flow", .owner = "io"});
    const std::unique_ptr<GenerationHost> host = started(changed);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(host->generation(), 2U);
    EXPECT_TRUE(host->check(scada::monotonic_ns()).foreign_attached.empty());
}

// A header that does not start with the magic is not read as a layout
// version at all: no other field of it is trusted.
TEST_F(Host, AHeaderWithAnotherMagicIsNotReadAsAnotherLayout) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    {
        const MappedRegion header = map_header(1);
        ASSERT_TRUE(header.valid());
        auto& region = shared_at<RegionHeader>(header.bytes(), 0);
        region.magic = ~region.magic;
        region.layout_version = 1;
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->check(scada::monotonic_ns()).foreign_attached.empty());
}

TEST_F(Host, DirectoriesLeftByACrashWhileBuildingAreRemoved) {
    // A generation without header, one with a half-built header, and a
    // stale link under its temporary name. Nothing points to them.
    std::filesystem::create_directory(generation_dir(LEFT_EMPTY));
    std::filesystem::create_directory(generation_dir(LEFT_HALF_BUILT));
    touch(generation_dir(LEFT_HALF_BUILT) / ".tmp.header.4242");
    std::filesystem::create_directory(generation_dir(LEFT_HALF_BUILT) / "sub");
    std::filesystem::create_symlink("gen-7", base() / ".tmp.current.4242");
    // Not a generation name: left alone.
    std::filesystem::create_directory(base() / "gen-08");

    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    // Numbers are not used twice, even of generations that are gone.
    EXPECT_EQ(host->generation(), LEFT_HALF_BUILT + 1);
    EXPECT_EQ(current_target(), "gen-8");
    EXPECT_EQ(names_in(base()),
              (std::vector<std::string>{"current", "gen-08", "gen-8"}));
    EXPECT_EQ(host->notes(), (std::vector<std::string>{"gen-5 was removed",
                                                       "gen-7 was removed"}));
}

TEST_F(Host, CurrentThatPointsNowhereUsefulIsReplaced) {
    std::filesystem::create_symlink("elsewhere", base() / "current");
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(first->generation(), 1U);
        EXPECT_EQ(current_target(), "gen-1");
        EXPECT_EQ(first->notes(),
                  (std::vector<std::string>{
                      "current does not point to a generation"}));
    }
    // A link to a generation that does not exist.
    std::filesystem::remove(base() / "current");
    std::filesystem::create_symlink(generation_dir_name(LEFT_DANGLING),
                                    base() / "current");
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(host->generation(), LEFT_DANGLING + 1);
    // gen-1 had no process attached any more.
    EXPECT_EQ(names_in(base()),
              (std::vector<std::string>{"current", "gen-10"}));
    EXPECT_EQ(current_target(), "gen-10");
}

TEST_F(Host, CurrentThatIsNotALinkStopsTheStart) {
    touch(base() / "current");
    EXPECT_EQ(start().status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(names_in(base()), std::vector<std::string>{"current"});
}

// Conformance test 9, third part.
TEST_F(Host, Conformance09BaseDirectoryWithWrongOwnerOrModeIsRefused) {
    ASSERT_EQ(::chmod(base().c_str(), GROUP_WRITABLE_BASE_MODE), 0);
    EXPECT_EQ(start().status().code(), StatusCode::PERMISSION_DENIED);
    EXPECT_NE(detail().find("mode 2750"), std::string::npos) << detail();
    ASSERT_EQ(::chmod(base().c_str(), BASE_DIR_MODE), 0);

    // scada-tagd running as another user than the owner of the directory.
    TagSet set = tag_set();
    set.processes.at(0).uid = other_uid();
    std::string why;
    EXPECT_EQ(GenerationHost::start(
                  set,
                  {.base_dir = base().string(),
                   .tagd_uid = other_uid(),
                   .retain_dir = {},
                   .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS},
                  why)
                  .status()
                  .code(),
              StatusCode::PERMISSION_DENIED);
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

TEST_F(Host, MissingBaseDirectoryIsNotCreated) {
    std::string why;
    const std::filesystem::path missing = root() / "none";
    EXPECT_EQ(GenerationHost::start(
                  tag_set(),
                  {.base_dir = missing.string(),
                   .tagd_uid = uid(),
                   .retain_dir = {},
                   .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS},
                  why)
                  .status()
                  .code(),
              StatusCode::NOT_FOUND);
    EXPECT_FALSE(std::filesystem::exists(missing));
}

TEST_F(Host, TagSetMustHoldTheProcessTagdWithTheUidOfTheCaller) {
    TagSet set = tag_set();
    set.processes.erase(set.processes.begin());
    EXPECT_EQ(start(set).status().code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(detail(), "the tag set has no process named tagd");

    set = tag_set();
    set.processes.at(0).uid = other_uid();
    EXPECT_EQ(start(set).status().code(), StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(detail().find("runs as user"), std::string::npos) << detail();

    // A tag set that is not valid is refused as `validate` refuses it.
    set = tag_set();
    set.tags.push_back(set.tags.front());
    EXPECT_EQ(start(set).status().code(), StatusCode::ALREADY_EXISTS);
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

// The fixtures' check that a host's lock is free once it is gone (#638):
// while a host runs, it reports the lock with its holders, this process's
// fd and the /proc/locks line with this pid; after the host, it finds the
// lock free at once.
TEST_F(Host, TheLockCheckNamesWhoHoldsTheBaseDirectory) {
    EXPECT_EQ(base_lock_refused(base()), "");
    {
        const std::unique_ptr<GenerationHost> host = started();
        ASSERT_NE(host, nullptr);
        const std::string held = base_lock_refused(base());
        EXPECT_NE(held.find("the base directory is still locked"),
                  std::string::npos)
            << held;
        EXPECT_NE(held.find("of this process names the base directory"),
                  std::string::npos)
            << held;
        EXPECT_NE(held.find("thread "), std::string::npos) << held;
        EXPECT_NE(held.find("/proc/locks: "), std::string::npos) << held;
        EXPECT_NE(held.find(" FLOCK "), std::string::npos) << held;
        EXPECT_NE(held.find(" " + std::to_string(::getpid()) + " "),
                  std::string::npos)
            << held;
    }
    EXPECT_EQ(base_lock_refused(base()), "");
}

TEST_F(Host, SecondInstanceOnTheSameBaseDirectoryIsRefused) {
    const std::unique_ptr<GenerationHost> first = started();
    ASSERT_NE(first, nullptr);
    const ino_t header = inode_of(generation_dir(1) / "header");

    EXPECT_EQ(start().status().code(), StatusCode::ALREADY_EXISTS);
    // Not even with another tag set does it build anything.
    TagSet changed = tag_set();
    changed.tags.clear();
    EXPECT_EQ(start(changed).status().code(), StatusCode::ALREADY_EXISTS);
    EXPECT_EQ(names_in(base()), (std::vector<std::string>{"current", "gen-1"}));
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_EQ(inode_of(generation_dir(1) / "header"), header);
}

// Regions the file system has no room for: the generation is not published.
TEST_F(Host, TagSetThatDoesNotFitTheFileSystemIsRefused) {
    TagSet set = tag_set();
    for (int i = 0; i < HUGE_QUEUES; ++i) {
        set.queues.push_back({.name = "events.big" + std::to_string(i),
                              .producer = "io",
                              .consumer = "web",
                              .capacity = MAX_QUEUE_CAPACITY});
    }
    EXPECT_EQ(start(set).status().code(), StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_NE(detail().find("bytes free"), std::string::npos) << detail();
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

// Conformance test 11, second part, as far as it can be shown without a
// full file system: when the header file cannot get its size, the start
// fails with an error and leaves nothing behind. The limit on the file size
// stands in for the full file system. Exceeding it raises SIGXFSZ, which is
// blocked here and taken out of the queue afterwards.
TEST_F(Host, Conformance11HeaderThatCannotBeAllocatedFailsWithAnError) {
    sigset_t blocked{};
    sigset_t previous_mask{};
    ASSERT_EQ(::sigemptyset(&blocked), 0);
    ASSERT_EQ(::sigaddset(&blocked, SIGXFSZ), 0);
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, &blocked, &previous_mask), 0);
    rlimit previous{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &previous), 0);
    const rlimit small{.rlim_cur = TINY_FILE_LIMIT,
                       .rlim_max = previous.rlim_max};
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &small), 0);

    const Result<GenerationHost> host = start();

    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &previous), 0);
    const std::timespec no_wait{};
    static_cast<void>(::sigtimedwait(&blocked, nullptr, &no_wait));
    ASSERT_EQ(::pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr), 0);

    EXPECT_EQ(host.status().code(), StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_NE(detail().find(".tmp.header."), std::string::npos) << detail();
    EXPECT_TRUE(std::filesystem::is_empty(base()));
}

TEST_F(Host, StartAfterAFailedStartBeginsAtGenerationOne) {
    TagSet set = tag_set();
    set.tags.push_back(set.tags.front());
    ASSERT_FALSE(start(set).ok());
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(host->generation(), 1U);
}

// Conformance test 5, the part of scada-tagd, with the times given so that
// the limits are exact. The integration test does the same with real
// processes and SIGKILL.
TEST_F(Host, Conformance05EveryProcessIsDownUntilItAttaches) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    // A new generation starts with every process down but scada-tagd,
    // which is never down.
    EXPECT_EQ(host->is_down("io"), true);
    EXPECT_EQ(host->is_down("web"), true);
    EXPECT_EQ(host->is_down("tagd"), false);
    EXPECT_EQ(host->is_down("nobody"), std::nullopt);

    // Nobody has attached yet: that is no change.
    EXPECT_TRUE(host->check(START_NS).changes.empty());
    EXPECT_EQ(host->is_down("io"), true);
    EXPECT_EQ(host->is_down("tagd"), false);

    // Attached but still STARTING: down until it is RUNNING and beats.
    OwnProcRegion peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    EXPECT_TRUE(host->check(START_NS).changes.empty());
    peer.set_state(ProcessState::RUNNING);
    peer.heartbeat(START_NS);
    EXPECT_EQ(changes_of(host->check(START_NS)),
              (Changes{{"io", DownReason::NONE}}));
    EXPECT_EQ(host->is_down("io"), false);
}

// Issue #44: a process can attach as soon as `current` is switched, before
// the first liveness check of scada-tagd. It is reported up at that check.
TEST_F(Host, AProcessThatAttachesBeforeTheFirstCheckIsReportedUp) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const OwnProcRegion peer = running_io(1, START_NS);
    ASSERT_TRUE(peer.valid());
    const CheckReport report = host->check(START_NS);
    EXPECT_EQ(changes_of(report), (Changes{{"io", DownReason::NONE}}));
    EXPECT_EQ(report.not_attached, std::vector<std::string>{"web"});
    EXPECT_EQ(host->is_down("io"), false);
    EXPECT_EQ(host->is_down("web"), true);
}

// Issue #60: a process that has not attached to a new generation is no
// change (D-38), so the first check names it separately, once. A process
// that has a region, even one that is not RUNNING yet, has attached.
TEST_F(Host, TheFirstCheckOfANewGenerationNamesTheProcessesNotAttached) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const OwnProcRegion peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    const CheckReport first = host->check(START_NS);
    EXPECT_TRUE(first.changes.empty());
    EXPECT_EQ(first.not_attached, std::vector<std::string>{"web"});

    // Only the first check; the flags are unchanged by it.
    EXPECT_TRUE(host->check(START_NS).not_attached.empty());
    EXPECT_EQ(host->is_down("web"), true);
    EXPECT_EQ(host->is_down("io"), true);
}

TEST_F(Host, TheFirstCheckNamesEveryProcessWhenNoneHasAttached) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_EQ(host->check(START_NS).not_attached,
              (std::vector<std::string>{"io", "web"}));
}

// A reused generation keeps the flags and the log of the scada-tagd that
// created it; the processes not attached were named then.
TEST_F(Host, AReusedGenerationNamesNoProcessNotAttached) {
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        EXPECT_FALSE(first->check(START_NS).not_attached.empty());
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    ASSERT_TRUE(host->reused());
    EXPECT_TRUE(host->check(START_NS).not_attached.empty());
    EXPECT_EQ(host->is_down("web"), true);
}

TEST_F(Host, Conformance05ProcessIsDownOnceItsHeartbeatIsOlderThanItsTimeout) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const OwnProcRegion peer = running_io(1, START_NS);
    ASSERT_TRUE(peer.valid());
    static_cast<void>(host->check(START_NS));
    ASSERT_EQ(host->is_down("io"), false);

    // The heartbeat stops, as after SIGKILL. Exactly the timeout old is
    // not yet older than the timeout.
    EXPECT_TRUE(host->check(START_NS + IO_TIMEOUT_NS).changes.empty());
    EXPECT_EQ(host->is_down("io"), false);
    EXPECT_EQ(changes_of(host->check(START_NS + IO_TIMEOUT_NS + 1)),
              (Changes{{"io", DownReason::HEARTBEAT_STALE}}));
    EXPECT_EQ(host->is_down("io"), true);
}

TEST_F(Host, Conformance05RestartedProcessIsUpAgain) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    { const OwnProcRegion killed = running_io(1, START_NS); }
    const std::int64_t later = START_NS + IO_TIMEOUT_NS + 1;
    static_cast<void>(host->check(later));
    ASSERT_EQ(host->is_down("io"), true);

    // The process is restarted: it reuses its region and beats again.
    const OwnProcRegion peer = running_io(1, later);
    ASSERT_TRUE(peer.valid());
    EXPECT_TRUE(peer.reused());
    EXPECT_EQ(changes_of(host->check(later)),
              (Changes{{"io", DownReason::NONE}}));
    EXPECT_EQ(host->is_down("io"), false);
}

// Conformance test 6, the part of scada-tagd: a clean stop is marked at
// the next check, whatever the heartbeat.
TEST_F(Host, Conformance06CleanStopIsMarkedAtTheNextCheck) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = running_io(1, START_NS);
    ASSERT_TRUE(peer.valid());
    static_cast<void>(host->check(START_NS));
    ASSERT_EQ(host->is_down("io"), false);

    peer.set_state(ProcessState::STOPPING);
    EXPECT_EQ(changes_of(host->check(START_NS)),
              (Changes{{"io", DownReason::NOT_RUNNING}}));
    EXPECT_EQ(host->is_down("io"), true);
}

TEST_F(Host, DownFlagIsWhatOtherProcessesSeeInTheHeader) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const MappedRegion header = map_header(1);
    ASSERT_TRUE(header.valid());
    // In process index order: io, tagd, web.
    EXPECT_EQ(down_flags(header), (std::vector<std::uint32_t>{1, 0, 1}));
    static_cast<void>(host->check(START_NS));
    EXPECT_EQ(down_flags(header), (std::vector<std::uint32_t>{1, 0, 1}));

    const OwnProcRegion peer = running_io(1, START_NS);
    ASSERT_TRUE(peer.valid());
    static_cast<void>(host->check(START_NS));
    EXPECT_EQ(down_flags(header), (std::vector<std::uint32_t>{0, 0, 1}));
}

// Conformance test 9, first part: what does not belong in the generation
// directory is removed at the liveness check.
TEST_F(Host, Conformance09SweepRemovesUnlistedEntriesAndThoseOfTheWrongUser) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::filesystem::path dir = generation_dir(1);
    const OwnProcRegion peer = attach_io(1);
    ASSERT_TRUE(peer.valid());

    // Listed and of the right user: stay. `strings.io` is listed because
    // the owner has a string tag.
    touch(dir / "tags.io");
    touch(dir / "changes.io");
    touch(dir / "strings.io");
    touch(dir / "events.io");
    touch(dir / ".tmp.tags.io.4242");  // a region being created
    // Listed, but the header gives the process `web` to another user than
    // the one that created the file.
    touch(dir / "proc.web");
    touch(dir / ".tmp.proc.web.4242");
    // Not listed.
    touch(dir / "proc.nobody");
    touch(dir / "tags.web");
    touch(dir / "core");
    touch(dir / ".tmp.tags.io.x1");
    touch(dir / ".tmp.unknown.1");
    std::filesystem::create_symlink("header", dir / "link");
    std::filesystem::create_directory(dir / "empty-dir");

    EXPECT_EQ(
        removed_by(host->check(START_NS)),
        (std::vector<std::string>{".tmp.proc.web.4242", ".tmp.tags.io.x1",
                                  ".tmp.unknown.1", "core", "empty-dir", "link",
                                  "proc.nobody", "proc.web", "tags.web"}));
    EXPECT_EQ(names_in(dir),
              (std::vector<std::string>{".tmp.tags.io.4242", "changes.io",
                                        "events.io", "header", "proc.io",
                                        "proc.tagd", "strings.io", "tags.io"}));
    EXPECT_TRUE(host->check(START_NS).swept.empty());
}

TEST_F(Host, EntryThatCannotBeRemovedIsReportedOnce) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::filesystem::path stuck = generation_dir(1) / "stuck";
    std::filesystem::create_directory(stuck);
    touch(stuck / "file");

    const CheckReport first = host->check(START_NS);
    ASSERT_EQ(first.swept.size(), 1U);
    EXPECT_EQ(first.swept.front().name, "stuck");
    EXPECT_FALSE(first.swept.front().removed);
    EXPECT_TRUE(host->check(START_NS).swept.empty());

    // Once it can be removed it is, and that is reported.
    std::filesystem::remove(stuck / "file");
    EXPECT_EQ(removed_by(host->check(START_NS)),
              std::vector<std::string>{"stuck"});
    EXPECT_FALSE(std::filesystem::exists(stuck));
}

TEST_F(Host, ReuseSweepsBeforeItAttachesItsOwnRegion) {
    { const std::unique_ptr<GenerationHost> first = started(); }
    // `proc.web` stands for any file of a user the header does not expect;
    // for `proc.tagd` itself the wrong user cannot be made without one.
    touch(generation_dir(1) / "proc.web");
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->reused());
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1) / "proc.web"));
}

// Section 11.3, step 1, on a running host: the next generation becomes
// `current` with `proc.tagd` RUNNING in it, the old one is RETIRING, and
// the host now acts on the new one. Once the old one's last process is
// gone, `check` removes it, which shows that the host released its own
// `proc.tagd` there.
TEST_F(Host, AChangeWhileRunningSwitchesCurrentAndRetiresTheOld) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    OwnProcRegion peer = attach_io(1);
    ASSERT_TRUE(peer.valid());
    std::string change_detail;
    ASSERT_TRUE(host->change(changed_tag_set(), change_detail).ok())
        << change_detail;
    EXPECT_EQ(host->generation(), 2U);
    EXPECT_EQ(current_target(), "gen-2");
    EXPECT_EQ(state_of(map_header(1)), to_raw(GenerationState::RETIRING));
    EXPECT_EQ(state_of(map_header(2)), to_raw(GenerationState::RUNNING));
    EXPECT_NE(std::ranges::find(host->notes(), "gen-1 is set to RETIRING"),
              host->notes().end());
    EXPECT_TRUE(std::filesystem::exists(generation_dir(2) / "proc.tagd"));
    // The process of gen-1 holds it while it is attached.
    static_cast<void>(host->check(scada::monotonic_ns()));
    EXPECT_TRUE(std::filesystem::exists(generation_dir(1)));
    peer = OwnProcRegion();
    static_cast<void>(host->check(scada::monotonic_ns()));
    EXPECT_EQ(names_in(base()), (std::vector<std::string>{"current", "gen-2"}));
    // The host of gen-2 checks gen-2: `io` has not attached there.
    EXPECT_EQ(host->is_down("io"), std::optional<bool>(true));
}

// After a change, scada-tagd's own process in the old generation is
// STOPPING, so that its owner counts as gone there (section 11.3, step 3),
// its process in the new one is RUNNING, and the host gives the new tag
// set's check interval.
TEST_F(Host, AChangeLeavesTheOldProcessStoppingAndTakesTheNewInterval) {
    constexpr std::uint32_t NEW_CHECK_MS = 100;
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const Fd old_file = open_file(generation_dir(1) / "proc.tagd");
    const Result<MappedRegion> old_memory = MappedRegion::map(
        old_file.get(), proc_region_size(1), MapAccess::READ_ONLY);
    ASSERT_TRUE(old_memory.ok());
    const ProcHeader& old_proc =
        shared_at<ProcHeader>(old_memory.value().bytes(), sizeof(RegionHeader));
    ASSERT_EQ(old_proc.state, to_raw(ProcessState::RUNNING));
    TagSet changed = changed_tag_set();
    changed.heartbeat_check_ms = NEW_CHECK_MS;
    std::string change_detail;
    ASSERT_TRUE(host->change(changed, change_detail).ok()) << change_detail;
    EXPECT_EQ(old_proc.state, to_raw(ProcessState::STOPPING));
    const Fd new_file = open_file(generation_dir(2) / "proc.tagd");
    const Result<MappedRegion> new_memory = MappedRegion::map(
        new_file.get(), proc_region_size(1), MapAccess::READ_ONLY);
    ASSERT_TRUE(new_memory.ok());
    EXPECT_EQ(
        shared_at<ProcHeader>(new_memory.value().bytes(), sizeof(RegionHeader))
            .state,
        to_raw(ProcessState::RUNNING));
    EXPECT_EQ(host->heartbeat_check_ms(), NEW_CHECK_MS);
}

// A tag set the change refuses leaves the running generation as it was:
// another user for `tagd`, or no room for the new generation.
TEST_F(Host, AChangeToATagSetOfAnotherUserLeavesTheGenerationAsItWas) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    TagSet other_user = changed_tag_set();
    other_user.processes.front().uid = other_uid();
    std::string change_detail;
    EXPECT_EQ(host->change(other_user, change_detail).code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(change_detail.find("uid"), std::string::npos) << change_detail;
    EXPECT_TRUE(unchanged(*host));
}

TEST_F(Host, AChangeThatDoesNotFitLeavesTheGenerationAsItWas) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    std::string change_detail;
    EXPECT_EQ(host->change(too_big(changed_tag_set()), change_detail).code(),
              StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(unchanged(*host));
}

// A failure at the last step before the switch (the link `current` cannot
// be made) removes the new generation, keeps the old one current and
// running with this host on it, and a later change succeeds (the lead's
// ruling on D-228: a fault of the unit while running keeps the generation).
TEST_F(Host, AChangeThatFailsMidwayLeavesNothingOfTheNewGeneration) {
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::filesystem::path blocker =
        base() / temporary_name("current", ::getpid());
    std::filesystem::create_directory(blocker);
    std::string change_detail;
    EXPECT_EQ(host->change(changed_tag_set(), change_detail).code(),
              StatusCode::IO_ERROR);
    EXPECT_NE(change_detail.find("current"), std::string::npos)
        << change_detail;
    EXPECT_EQ(host->generation(), 1U);
    EXPECT_EQ(current_target(), "gen-1");
    EXPECT_FALSE(std::filesystem::exists(generation_dir(2)));
    EXPECT_EQ(state_of(map_header(1)), to_raw(GenerationState::RUNNING));
    // Still the host of gen-1, with its own process up.
    static_cast<void>(host->check(scada::monotonic_ns()));
    EXPECT_EQ(host->is_down("tagd"), std::optional<bool>(false));

    std::filesystem::remove(blocker);
    ASSERT_TRUE(host->change(changed_tag_set(), change_detail).ok())
        << change_detail;
    EXPECT_EQ(host->generation(), 2U);
    EXPECT_EQ(current_target(), "gen-2");
}

// Issue #234, decision D-304: a retired generation whose header has another
// layout version stays while any of its `proc` regions is locked, where the
// timeout of section 11.3 removed it; it goes at the first check after its
// last lock is released. The directories here are made as an older build
// leaves them: a header of 12 bytes (D-300 reads no more) and `proc` files
// whose locks the test holds.
class KeptGeneration : public Host {
protected:
    static constexpr std::uint32_t EARLIER = 1;
    static_assert(EARLIER < LAYOUT_VERSION);
    static constexpr std::int64_t TIMEOUT_NS =
        std::int64_t{RETIRED_GENERATION_TIMEOUT_MS} * 1'000'000;
    static constexpr std::int64_t SECOND_NS = 1'000'000'000;

    // Makes `generation` a directory of layout version `version` with the
    // `proc` files of `processes`, and returns the descriptors that hold
    // their locks. With `short_header`, the header holds only its magic, so
    // that no version can be read from it.
    [[nodiscard]] std::vector<Fd> foreign_generation(
        std::uint64_t generation, const std::vector<std::string>& processes,
        std::uint32_t version = EARLIER, bool short_header = false) {
        const std::filesystem::path dir = generation_dir(generation);
        std::filesystem::create_directory(dir);
        const auto magic = std::bit_cast<std::array<char, 8>>(REGION_MAGIC);
        const auto layout = std::bit_cast<std::array<char, 4>>(version);
        {
            std::ofstream header(dir / "header", std::ios::binary);
            header.write(magic.data(), magic.size());
            if (!short_header) {
                header.write(layout.data(), layout.size());
            }
        }
        std::vector<Fd> locks;
        for (const std::string& process : processes) {
            const std::filesystem::path path = dir / ("proc." + process);
            touch(path);
            Fd lock = open_file(path);
            EXPECT_EQ(::flock(lock.get(), LOCK_EX | LOCK_NB), 0) << path;
            locks.push_back(std::move(lock));
        }
        return locks;
    }

    [[nodiscard]] bool exists(std::uint64_t generation) const {
        return std::filesystem::exists(generation_dir(generation));
    }

    // The one record of `generation` in `report`, if there is one.
    [[nodiscard]] static std::optional<RetiredGeneration> record_of(
        const CheckReport& report, std::uint64_t generation) {
        for (const RetiredGeneration& retired : report.retired) {
            if (retired.generation == generation) {
                return retired;
            }
        }
        return std::nullopt;
    }

    static constexpr std::uint64_t FOREIGN = 5;

    // The outcome of `record`: generation, kept, removed, timed_out,
    // abandoned, was_kept, no `still_attached`, layout version. One value,
    // so that a test compares it in one expectation.
    using Outcome = std::tuple<std::uint64_t, bool, bool, bool, bool, bool,
                               bool, std::uint32_t>;
    [[nodiscard]] static Outcome outcome_of(const RetiredGeneration& record) {
        return {record.generation,
                record.kept,
                record.removed,
                record.timed_out,
                record.abandoned,
                record.was_kept,
                record.still_attached.empty(),
                record.layout_version};
    }

    // The holders of `record`: process and whether its lock is unknown.
    [[nodiscard]] static std::vector<std::pair<std::string, bool>> holders_of(
        const RetiredGeneration& record) {
        std::vector<std::pair<std::string, bool>> holders;
        holders.reserve(record.holders.size());
        for (const RetiredGeneration::Holder& holder : record.holders) {
            holders.emplace_back(holder.process, holder.lock_unknown);
        }
        return holders;
    }

    // `report` holds one record, of FOREIGN kept, held by "io" and "web".
    // No pid is read from a header of another layout version, so there is
    // no `still_attached`.
    static void expect_kept_io_and_web(const CheckReport& report) {
        ASSERT_EQ(report.retired.size(), 1U);
        const RetiredGeneration& kept = report.retired[0];
        EXPECT_EQ(outcome_of(kept), Outcome(FOREIGN, true, false, false, false,
                                            false, true, EARLIER));
        const std::vector<std::pair<std::string, bool>> expected{
            {"io", false}, {"web", false}};
        EXPECT_EQ(holders_of(kept), expected);
    }

    // `report` removes FOREIGN as a kept generation, not by the timeout.
    static void expect_removed_as_kept(const CheckReport& report) {
        const std::optional<RetiredGeneration> removed =
            record_of(report, FOREIGN);
        ASSERT_TRUE(removed.has_value());
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
        EXPECT_EQ(outcome_of(*removed), Outcome(FOREIGN, false, true, false,
                                                false, true, true, EARLIER));
    }

    // Checks at each multiple of the timeout in `times`: no record, and the
    // generation stays.
    void expect_quiet(GenerationHost& host, std::int64_t start,
                      std::initializer_list<std::int64_t> times) const {
        for (const std::int64_t time : times) {
            const bool quiet =
                host.check(start + (time * TIMEOUT_NS)).retired.empty();
            EXPECT_TRUE(quiet && exists(FOREIGN)) << time;
        }
    }
};

// K1, K2.
TEST_F(KeptGeneration, ItStaysWhileLockedAndGoesAtTheFirstCheckAfterRelease) {
    std::vector<Fd> locks = foreign_generation(FOREIGN, {"io", "web"});
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::int64_t start = scada::monotonic_ns();

    EXPECT_FALSE(record_of(host->check(start + (TIMEOUT_NS / 2)), FOREIGN));
    // At the timeout: one record, kept, in place of the timeout's removal.
    expect_kept_io_and_web(host->check(start + TIMEOUT_NS));
    EXPECT_TRUE(exists(FOREIGN));

    // Not reported again, and not abandoned, however long it stays.
    constexpr std::int64_t LONG = 100;
    expect_quiet(*host, start, {2, 3, LONG});

    // One lock released: still kept, and still not reported again.
    locks.pop_back();
    expect_quiet(*host, start, {LONG + 1});

    // The last one released: removed at the next check, as kept, not by
    // the timeout.
    locks.clear();
    expect_removed_as_kept(host->check(start + ((LONG + 2) * TIMEOUT_NS)));
    EXPECT_FALSE(exists(FOREIGN));
}

// K3: a generation of this layout version is removed at the timeout, its
// process still attached, as section 11.3 always did.
TEST_F(KeptGeneration, ASameLayoutGenerationIsStillRemovedAtTheTimeout) {
    OwnProcRegion peer;
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        peer = attach_io(1);
        ASSERT_TRUE(peer.valid());
    }
    TagSet changed = tag_set();
    changed.tags.push_back({.name = "plant.flow", .owner = "io"});
    const std::unique_ptr<GenerationHost> host = started(changed);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(host->generation(), 2U);
    const std::int64_t start = scada::monotonic_ns();

    const CheckReport report = host->check(start + TIMEOUT_NS);
    const std::optional<RetiredGeneration> retired = record_of(report, 1);
    ASSERT_TRUE(retired.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_TRUE(retired->removed);
    EXPECT_TRUE(retired->timed_out);
    EXPECT_FALSE(retired->kept);
    EXPECT_FALSE(retired->was_kept);
    ASSERT_EQ(retired->still_attached.size(), 1U);
    EXPECT_TRUE(retired->still_attached[0].starts_with("io (pid "));
    // NOLINTEND(bugprone-unchecked-optional-access)
    EXPECT_FALSE(exists(1));
}

// K4: one of another layout version whose locks go before the timeout is
// removed at the next check, as before; nothing is kept.
TEST_F(KeptGeneration, OneReleasedBeforeTheTimeoutIsRemovedAsBefore) {
    std::vector<Fd> locks = foreign_generation(FOREIGN, {"io"});
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::int64_t start = scada::monotonic_ns();
    EXPECT_FALSE(record_of(host->check(start), FOREIGN));
    locks.clear();
    const std::optional<RetiredGeneration> removed =
        record_of(host->check(start + 1), FOREIGN);
    ASSERT_TRUE(removed.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_TRUE(removed->removed);
    EXPECT_FALSE(removed->timed_out);
    EXPECT_FALSE(removed->was_kept);
    // NOLINTEND(bugprone-unchecked-optional-access)
    EXPECT_FALSE(exists(FOREIGN));
}

// K5: the record is once per life of scada-tagd: after a restart it comes
// again, at the timeout counted from that start.
TEST_F(KeptGeneration, ItIsReportedOnceAgainAfterARestart) {
    const std::vector<Fd> locks = foreign_generation(FOREIGN, {"io"});
    {
        const std::unique_ptr<GenerationHost> first = started();
        ASSERT_NE(first, nullptr);
        const std::int64_t start = scada::monotonic_ns();
        const CheckReport report = first->check(start + TIMEOUT_NS);
        ASSERT_EQ(report.retired.size(), 1U);
        EXPECT_TRUE(report.retired[0].kept);
        EXPECT_TRUE(first->check(start + (2 * TIMEOUT_NS)).retired.empty());
    }
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(exists(FOREIGN));
    const std::int64_t start = scada::monotonic_ns();
    EXPECT_TRUE(host->check(start + (TIMEOUT_NS / 2)).retired.empty());
    const CheckReport report = host->check(start + TIMEOUT_NS);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_TRUE(report.retired[0].kept);
    EXPECT_TRUE(host->check(start + (2 * TIMEOUT_NS)).retired.empty());
    EXPECT_TRUE(exists(FOREIGN));
}

// K6: a header whose version cannot be read is not taken for one of
// another version: the timeout removes the generation, locked or not.
TEST_F(KeptGeneration, OneWhoseVersionCannotBeReadIsRemovedAtTheTimeout) {
    const std::vector<Fd> locks =
        foreign_generation(FOREIGN, {"io"}, EARLIER, /*short_header=*/true);
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::int64_t start = scada::monotonic_ns();
    const std::optional<RetiredGeneration> removed =
        record_of(host->check(start + TIMEOUT_NS), FOREIGN);
    ASSERT_TRUE(removed.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_TRUE(removed->removed);
    EXPECT_TRUE(removed->timed_out);
    EXPECT_FALSE(removed->kept);
    // NOLINTEND(bugprone-unchecked-optional-access)
    EXPECT_FALSE(exists(FOREIGN));
}

// K7: the bound of section 3.3, twice the timeout before a generation that
// cannot be removed is abandoned, counts from the release of the last lock
// of a kept one, not from its retirement. A subdirectory holding a file
// makes the removal, one level deep, fail.
TEST_F(KeptGeneration, ItsAbandonmentCountsFromTheRelease) {
    std::vector<Fd> locks = foreign_generation(FOREIGN, {"io"});
    std::filesystem::create_directory(generation_dir(FOREIGN) / "stuck");
    touch(generation_dir(FOREIGN) / "stuck" / "file");
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::int64_t start = scada::monotonic_ns();
    const CheckReport kept = host->check(start + (2 * TIMEOUT_NS));
    ASSERT_EQ(kept.retired.size(), 1U);
    EXPECT_TRUE(kept.retired[0].kept);

    locks.clear();
    const std::int64_t release = start + (3 * TIMEOUT_NS);
    const std::optional<RetiredGeneration> tried =
        record_of(host->check(release), FOREIGN);
    ASSERT_TRUE(tried.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_FALSE(tried->removed);
    EXPECT_FALSE(tried->abandoned);
    EXPECT_TRUE(tried->was_kept);
    // NOLINTEND(bugprone-unchecked-optional-access)
    const std::optional<RetiredGeneration> later =
        record_of(host->check(release + TIMEOUT_NS - SECOND_NS), FOREIGN);
    EXPECT_FALSE(later.has_value() && later->abandoned);
    const std::optional<RetiredGeneration> given_up =
        record_of(host->check(release + TIMEOUT_NS), FOREIGN);
    ASSERT_TRUE(given_up.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_TRUE(given_up->abandoned);
    EXPECT_TRUE(exists(FOREIGN));
}

// K8: a lock that cannot be tried counts as held (D-45): the generation is
// kept, and the process is named as one whose lock state is unknown. A
// symbolic link under a `proc` name cannot be opened (O_NOFOLLOW), even by
// root.
TEST_F(KeptGeneration, ALockThatCannotBeTriedKeepsItAndIsNamed) {
    const std::vector<Fd> locks = foreign_generation(FOREIGN, {});
    std::filesystem::create_symlink("nowhere",
                                    generation_dir(FOREIGN) / "proc.ghost");
    const std::unique_ptr<GenerationHost> host = started();
    ASSERT_NE(host, nullptr);
    const std::int64_t start = scada::monotonic_ns();
    const CheckReport report = host->check(start + TIMEOUT_NS);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_TRUE(report.retired[0].kept);
    ASSERT_EQ(report.retired[0].holders.size(), 1U);
    EXPECT_EQ(report.retired[0].holders[0].process, "ghost");
    EXPECT_TRUE(report.retired[0].holders[0].lock_unknown);
    ASSERT_EQ(report.foreign_attached.size(), 1U);
    EXPECT_TRUE(report.foreign_attached[0].lock_unknown);

    // Until the probe succeeds: here, the link removed.
    std::filesystem::remove(generation_dir(FOREIGN) / "proc.ghost");
    const std::optional<RetiredGeneration> removed =
        record_of(host->check(start + (2 * TIMEOUT_NS)), FOREIGN);
    ASSERT_TRUE(removed.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
    EXPECT_TRUE(removed->removed && removed->was_kept);
    EXPECT_FALSE(exists(FOREIGN));
}

}  // namespace
