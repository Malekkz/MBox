// Unit tests for the alive file on the side of scada-tagd (contract 1.2,
// section 12; decision D-171), through GenerationHost: which processes are
// stamped and with which clocks, what is carried from the file found at
// start, when the file is written, TRIPPED, the stamp before a generation
// switch, the stop, a failed write, and the wait for the clock at start.
// The clocks of the stamps come from the file system seam, so that every
// stamp is exact.

#include "alive_file.h"
#include "attach_fixture.h"
#include "attachment.h"
#include "layout.h"
#include "region_file.h"
#include "retain_file.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::Fd;
using scada::MappedRegion;
using scada::Result;
using Attached = std::unique_ptr<Attachment>;

constexpr mode_t RETAIN_DIR_MODE = 02750;
constexpr std::int64_t AN_HOUR = 3'600'000'000'000;
constexpr std::int64_t A_SECOND = 1'000'000'000;
// The period of the fixed clocks of the stamps, and the period of the table
// on the clock of the checks: short, so that no heartbeat goes stale.
constexpr std::int64_t PERIOD = 60 * A_SECOND;
constexpr std::int64_t MONO_PERIOD = 1'000'000;
constexpr std::int64_t REAL_START = 1'800'000'000'000'000'000;
// The clocks of a check, and later those of the write it hands over.
constexpr std::int64_t CHECK_AT = 5;
constexpr std::int64_t WRITE_AT = 9;
constexpr std::int64_t BOOT0 = 100 * AN_HOUR;
constexpr std::uint8_t THIS_BOOT_BYTE = 0x31;
constexpr std::uint64_t LEVEL = 42;

BootId this_boot() {
    BootId boot{};
    boot.fill(THIS_BOOT_BYTE);
    return boot;
}

// The clocks `later` after REAL_START in this boot.
RetainClockSample at(std::int64_t later, bool synced = true) {
    return {.realtime_ns = REAL_START + later,
            .boottime_ns = BOOT0 + later,
            .boot_id = this_boot(),
            .clock_synced = synced};
}

// The system's file calls, with clocks the test sets, the names of the
// files renamed into place in order, and a failure of the alive file's
// temporary on demand.
class TestOps final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        if (name.starts_with(".tmp.alive.") && fail_alive_.load()) {
            return EIO;
        }
        return system().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        const int error = system().rename(dir_fd, from, target);
        if (error == 0) {
            const std::scoped_lock lock(mutex_);
            renamed_.push_back(target);
        }
        return error;
    }
    int sync_directory(int dir_fd) noexcept override {
        return system().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system().unlink(dir_fd, name);
    }
    RetainClockSample clock_now() noexcept override {
        const std::scoped_lock lock(mutex_);
        if (!clocks_.empty()) {
            const RetainClockSample next = clocks_.front();
            clocks_.erase(clocks_.begin());
            return next;
        }
        return clock_;
    }

    void set_clock(const RetainClockSample& clock) {
        const std::scoped_lock lock(mutex_);
        clock_ = clock;
    }
    // Clocks given out one by one before `set_clock`'s.
    void queue_clocks(std::vector<RetainClockSample> clocks) {
        const std::scoped_lock lock(mutex_);
        clocks_ = std::move(clocks);
    }
    void fail_alive(bool fail) { fail_alive_.store(fail); }
    [[nodiscard]] std::vector<std::string> renamed() {
        const std::scoped_lock lock(mutex_);
        return renamed_;
    }

private:
    static RetainFileOps& system() noexcept { return system_retain_file_ops(); }
    std::mutex mutex_;
    RetainClockSample clock_ = at(0);
    std::vector<RetainClockSample> clocks_;
    std::vector<std::string> renamed_;
    std::atomic<bool> fail_alive_{false};
};

class AliveKeeper : public scada::tag::testing::AttachFixture {
protected:
    void SetUp() override {
        AttachFixture::SetUp();
        retain_ = root() / "retain";
        ASSERT_EQ(
            ::mkdir(retain_.c_str(), scada::tag::testing::PRIVATE_DIR_MODE), 0);
        ASSERT_EQ(::chmod(retain_.c_str(), RETAIN_DIR_MODE), 0);
    }

    [[nodiscard]] static TagSet retained_set() {
        TagSet set = tag_set();
        set.tags = {{.name = "plant.level",
                     .owner = "io",
                     .type = TagType::UINT64,
                     .retain = true}};
        return set;
    }

    // scada-tagd on `set`, with the test's clocks and a period of
    // MONO_PERIOD.
    void start(const TagSet& set, std::uint32_t clock_wait_ms = 0) {
        std::string detail;
        Result<GenerationHost> started = GenerationHost::start(
            set,
            {.base_dir = base().string(),
             .tagd_uid = uid(),
             .retain_dir = retain_.string(),
             .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS,
             .retain_file_ops = &ops_,
             .clock_wait_ms = clock_wait_ms,
             .alive_period_ns = MONO_PERIOD},
            detail);
        ASSERT_TRUE(started.ok())
            << started.status().message() << ": " << detail;
        host_ = std::make_unique<GenerationHost>(std::move(started).value());
    }
    void stop_host() { host_.reset(); }
    [[nodiscard]] GenerationHost& host() { return *host_; }

    // One check at `now` (CLOCK_MONOTONIC) with the clocks `clock`, then
    // what the writer finished.
    CheckReport round(std::int64_t now, const RetainClockSample& clock) {
        ops_.set_clock(clock);
        CheckReport report = host_->check(now);
        const CheckReport written = host_->wait_retained_written();
        report.retain_problems.insert(report.retain_problems.end(),
                                      written.retain_problems.begin(),
                                      written.retain_problems.end());
        return report;
    }

    [[nodiscard]] Attached attached(
        std::string_view process,
        std::map<std::string, std::int64_t, std::less<>> bounds = {},
        const RetainClockSample& clock = at(0)) const {
        std::string detail;
        Result<Attached> result =
            Attachment::attach(process,
                               {.base_dir = base().string(),
                                .retain_dir = retain_.string(),
                                .tagd_uid = uid(),
                                .retain_bounds = std::move(bounds),
                                .retain_clock = [clock] { return clock; }},
                               detail);
        EXPECT_TRUE(result.ok()) << result.status().message() << ": " << detail;
        return result.ok() ? std::move(result).value() : nullptr;
    }

    // The alive file on disk; nothing if there is no valid one.
    [[nodiscard]] std::optional<AliveFile> alive_file() const {
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        Result<AliveFile> file =
            read_alive_file(directory.get(), uid(), detail);
        if (!file.ok()) {
            return std::nullopt;
        }
        return std::move(file).value();
    }

    // The alive file on disk; an empty one, with a failed expectation, if
    // there is no valid one.
    [[nodiscard]] AliveFile on_disk() const {
        const std::optional<AliveFile> file = alive_file();
        EXPECT_TRUE(file.has_value()) << "no valid alive file";
        return file.value_or(AliveFile{});
    }

    // The stamp of `process` in the alive file, or nothing.
    [[nodiscard]] std::optional<RetainStamp> stamp_of(
        std::string_view process) const {
        const std::optional<AliveFile> file = alive_file();
        if (!file.has_value()) {
            return std::nullopt;
        }
        // `*file`, not a copy: `entry` points into the file.
        const AliveEntry* entry = find_alive(*file, process);
        return entry != nullptr ? std::optional<RetainStamp>(entry->stamp)
                                : std::nullopt;
    }

    void write_alive(const AliveFile& file) const {
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        ASSERT_TRUE(write_alive_file(directory.get(), file, detail).ok())
            << detail;
    }

    // The values of io on file: plant.level, its file stamped `stamp`.
    void write_values(const RetainStamp& stamp) const {
        RetainFile file;
        file.values = {{"plant.level", TagType::UINT64, LEVEL, 1}};
        file.written_time_ns = stamp.written_time_ns;
        file.written_boottime_ns = stamp.written_boottime_ns;
        file.boot_id = stamp.boot_id;
        file.clock_synced = stamp.clock_synced;
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        ASSERT_TRUE(write_retain_file(directory.get(), "io", file, detail).ok())
            << detail;
    }

    // The `proc` region of `process` in generation 1, as a process killed
    // a moment ago leaves it: RUNNING, with a heartbeat at `now`.
    void leave_as_killed(std::string_view process, std::int64_t now) const {
        const MappedRegion proc = map_file(proc_region_name(process));
        auto& header =
            shared_at<ProcHeader>(proc.bytes(), sizeof(RegionHeader));
        store_shared(header.state, to_raw(ProcessState::RUNNING),
                     std::memory_order_release);
        store_shared(header.heartbeat_mono_ns, now, std::memory_order_release);
    }

    [[nodiscard]] static std::uint8_t quality_of(Attachment& process,
                                                 std::string_view name) {
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        EXPECT_EQ(process.resolve(name, handle), SCADA_OK);
        scada_value value{};
        EXPECT_EQ(process.read(handle, value), SCADA_OK);
        return value.quality;
    }

    TestOps& ops() { return ops_; }

private:
    std::filesystem::path retain_;
    TestOps ops_;
    std::unique_ptr<GenerationHost> host_;
};

[[nodiscard]] RetainStamp stamp_at(std::int64_t later) {
    const RetainClockSample clock = at(later);
    return {.written_time_ns = clock.realtime_ns,
            .written_boottime_ns = clock.boottime_ns,
            .boot_id = clock.boot_id,
            .clock_synced = clock.clock_synced};
}

TEST_F(AliveKeeper, TheFirstCheckStampsTheProcessesAliveAtItsStart) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    // The check takes its clocks first: the stamp is that sample, not the
    // time of the write.
    ops().queue_clocks({at(CHECK_AT)});
    ops().set_clock(at(WRITE_AT));
    static_cast<void>(host().check(now));
    static_cast<void>(host().wait_retained_written());
    EXPECT_EQ(stamp_of("io"), stamp_at(CHECK_AT));
    EXPECT_EQ(stamp_of("tagd"), stamp_at(CHECK_AT));
    // web has not attached: no entry.
    EXPECT_EQ(stamp_of("web"), std::nullopt);
    EXPECT_EQ(on_disk().written.written_time_ns, REAL_START + WRITE_AT);
}

TEST_F(AliveKeeper, AnEntryFoundAtStartIsCarriedUntilItsProcessIsSeen) {
    AliveFile found;
    found.written = stamp_at(0);
    found.entries = {{"gone", stamp_at(3), false},
                     {"io", stamp_at(1), false},
                     {"web", stamp_at(2), true}};
    write_alive(found);
    start(retained_set());
    const Attached reader = attached("web");
    ASSERT_NE(reader, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR)));
    // io is down: carried as found. web is seen: stamped, TRIPPED gone with
    // its regions, which hold nothing restored BAD. `gone` is in no
    // generation: dropped.
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    ASSERT_NE(find_alive(file, "web"), nullptr);
    EXPECT_EQ(*find_alive(file, "io"), found.entries[1]);
    EXPECT_EQ(find_alive(file, "web")->stamp, stamp_at(AN_HOUR));
    EXPECT_FALSE(find_alive(file, "web")->tripped);
    EXPECT_EQ(find_alive(file, "gone"), nullptr);
}

TEST_F(AliveKeeper, AProcessThatStopsKeepsItsLastStamp) {
    start(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now, at(1)));
    feeder.reset();  // a clean stop: down at once
    static_cast<void>(round(now + MONO_PERIOD, at(PERIOD)));
    EXPECT_EQ(stamp_of("io"), stamp_at(1));
    EXPECT_EQ(stamp_of("tagd"), stamp_at(PERIOD));
}

TEST_F(AliveKeeper, TheFileIsWrittenAgainOnceAPeriodPassed) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now, at(0)));
    ASSERT_EQ(stamp_of("io"), stamp_at(0));
    // The heartbeat stays fresh for the checks below.
    static_cast<void>(round(now + 1, at(PERIOD - 1)));
    EXPECT_EQ(stamp_of("io"), stamp_at(0));  // not written yet
    ASSERT_EQ(feeder->heartbeat(), SCADA_OK);
    static_cast<void>(round(now + MONO_PERIOD, at(PERIOD)));
    EXPECT_EQ(stamp_of("io"), stamp_at(PERIOD));
}

// The race of decision D-171: the `proc` region of a process killed a
// moment ago still reads alive while its next life restores into a `tags`
// region of its own. scada-tagd must not stamp it then.
TEST_F(AliveKeeper, AProcessIsNotStampedWhileATagsRegionOfItsOwnersIsMissing) {
    write_values(stamp_at(0));
    AliveFile found;
    found.written = stamp_at(0);
    found.entries = {{"io", stamp_at(0), false}};
    write_alive(found);
    start(retained_set());
    {
        const Attached first = attached("io");
        ASSERT_NE(first, nullptr);
    }
    const std::int64_t now = scada::monotonic_ns();
    leave_as_killed("io", now);
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    static_cast<void>(round(now, at(2 * AN_HOUR)));
    // io read alive, but its region was not there: not stamped.
    EXPECT_EQ(stamp_of("io"), stamp_at(0));
    // The next life restores on the stamp of before: down two hours, so BAD
    // under a bound of one hour.
    const Attached next =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(quality_of(*next, "plant.level"), SCADA_QUALITY_BAD);
}

TEST_F(AliveKeeper, TrippedIsSetWhileARegionHoldsAKeptBadRestore) {
    write_values(stamp_at(0));
    start(retained_set());
    // The file is two hours old and no alive entry: BAD under one hour.
    const Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(quality_of(*feeder, "plant.level"), SCADA_QUALITY_BAD);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now, at(2 * AN_HOUR)));
    AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    // The owner writes the tag: no longer tripped once the period passed.
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder->resolve("plant.level", handle), SCADA_OK);
    scada_value value{};
    value.type = SCADA_TYPE_UINT64;
    value.quality = SCADA_QUALITY_GOOD;
    value.value = LEVEL + 1;
    ASSERT_EQ(feeder->write(handle, value), SCADA_OK);
    ASSERT_EQ(feeder->heartbeat(), SCADA_OK);
    static_cast<void>(round(now + MONO_PERIOD, at(2 * AN_HOUR + PERIOD)));
    file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_FALSE(find_alive(file, "io")->tripped);
}

// TRIPPED, then a short restart: the value judged too old stays BAD.
TEST_F(AliveKeeper, ATrippedValueStaysBadOverAShortRestart) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder =
            attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
        ASSERT_NE(feeder, nullptr);
        static_cast<void>(round(scada::monotonic_ns(), at(2 * AN_HOUR)));
    }
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    const Attached next =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR + A_SECOND));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(quality_of(*next, "plant.level"), SCADA_QUALITY_BAD);
}

TEST_F(AliveKeeper, AGenerationChangeStampsTheLiveProcessesBeforeTheSwitch) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    stop_host();
    ops().set_clock(at(AN_HOUR));
    TagSet changed = retained_set();
    changed.tags.push_back(
        {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
    start(changed);
    ASSERT_EQ(host().generation(), 2U);
    // On disk before any check of the new generation.
    EXPECT_EQ(stamp_of("io"), stamp_at(AN_HOUR));
    // The first check of the new scada-tagd still writes the file.
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR + 1)));
    EXPECT_EQ(stamp_of("tagd"), stamp_at(AN_HOUR + 1));
}

TEST_F(AliveKeeper, ACleanStopStampsTheLiveProcessesAfterTheOwnerFiles) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder->resolve("plant.level", handle), SCADA_OK);
    scada_value value{};
    value.type = SCADA_TYPE_UINT64;
    value.quality = SCADA_QUALITY_GOOD;
    value.value = LEVEL;
    ASSERT_EQ(feeder->write(handle, value), SCADA_OK);
    const std::size_t before = ops().renamed().size();
    ops().set_clock(at(3));
    static_cast<void>(host().flush_retained());
    EXPECT_EQ(stamp_of("io"), stamp_at(3));
    const std::vector<std::string> renamed = ops().renamed();
    ASSERT_EQ(renamed.size(), before + 2);
    EXPECT_EQ(renamed[before], "io.bin");
    EXPECT_EQ(renamed[before + 1], ".alive");
}

TEST_F(AliveKeeper, AFailedWriteIsReportedOnceAndTriedAgainAPeriodLater) {
    start(retained_set());
    ops().fail_alive(true);
    const std::int64_t now = scada::monotonic_ns();
    const auto alive_failures = [](const CheckReport& report) {
        return std::ranges::count_if(
            report.retain_problems, [](const RetainProblem& problem) {
                return problem.kind == RetainProblemKind::ALIVE_WRITE_FAILED;
            });
    };
    CheckReport report = round(now, at(0));
    EXPECT_EQ(alive_failures(report), 1);
    EXPECT_FALSE(alive_file().has_value());
    report = round(now + 1, at(1));  // not yet tried again
    EXPECT_EQ(alive_failures(report), 0);
    report = round(now + MONO_PERIOD, at(PERIOD));  // tried, failed: not again
    EXPECT_EQ(alive_failures(report), 0);
    ops().fail_alive(false);
    report = round(now + (2 * MONO_PERIOD), at(2 * PERIOD));
    EXPECT_EQ(alive_failures(report), 0);
    EXPECT_EQ(stamp_of("tagd"), stamp_at(2 * PERIOD));
}

// Contract 1.2, section 3.4: the wait for the clock at the first start in
// a boot.
TEST_F(AliveKeeper, AFirstStartWithoutASynchronisedClockWaitsAtMostTheBound) {
    constexpr std::uint32_t WAIT_MS = 300;
    ops().set_clock(at(0, false));
    start(retained_set(), WAIT_MS);
    const ClockWait& wait = host().clock_wait();
    EXPECT_TRUE(wait.waited);
    EXPECT_FALSE(wait.synced);
    EXPECT_GE(wait.waited_ms, WAIT_MS);
}

TEST_F(AliveKeeper, TheWaitEndsWhenTheClockIsSynchronised) {
    ops().queue_clocks({at(0, false), at(0, false)});
    ops().set_clock(at(0, true));
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    const ClockWait& wait = host().clock_wait();
    EXPECT_TRUE(wait.waited);
    EXPECT_TRUE(wait.synced);
    EXPECT_LT(wait.waited_ms, std::int64_t{DEFAULT_CLOCK_WAIT_MS});
}

TEST_F(AliveKeeper, NoWaitWithASynchronisedClockOrALaterStartInTheBoot) {
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    EXPECT_FALSE(host().clock_wait().waited);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    stop_host();
    // The alive file of this boot is there: a restart does not wait.
    ops().set_clock(at(2, false));
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    EXPECT_FALSE(host().clock_wait().waited);
}

}  // namespace
