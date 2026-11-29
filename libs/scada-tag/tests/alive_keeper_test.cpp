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
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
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
// The wait of an attach for FINAL files: no test here runs a liveness check
// while it attaches, so none can arrive, and the attach need not wait the
// whole RETAIN_FINAL_WAIT_NS for them.
constexpr std::int64_t FINAL_WAIT = 50'000'000;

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

// The clocks `later` after REAL_START in a boot whose boot_id is all
// `boot`.
RetainClockSample in_boot(std::uint8_t boot, std::int64_t later, bool synced) {
    BootId boot_id{};
    boot_id.fill(boot);
    return {.realtime_ns = REAL_START + later,
            .boottime_ns = later,
            .boot_id = boot_id,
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
        if (name.starts_with(".tmp.io.bin.")) {
            std::unique_lock lock(mutex_);
            released_.wait(lock, [this] { return !hang_retain_; });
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
    // A clock that moves only as the test moves it: the wait for the clock
    // is bounded on it.
    std::int64_t now_mono_ns() noexcept override { return mono_.load(); }
    void advance_mono(std::int64_t step_ns) { mono_.fetch_add(step_ns); }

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
    // While set, a write of io's retain file waits in its create.
    void hang_retain(bool hang) {
        {
            const std::scoped_lock lock(mutex_);
            hang_retain_ = hang;
        }
        released_.notify_all();
    }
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
    std::atomic<std::int64_t> mono_{1};
    bool hang_retain_ = false;
    std::condition_variable released_;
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
    // The pauses of the wait for the clock return at once, counted, and
    // the one numbered `stop_at` (from 1) says stop.
    void start(const TagSet& set, std::uint32_t clock_wait_ms = 0) {
        HostStartFailure failure = HostStartFailure::NONE;
        std::string detail;
        Result<GenerationHost> started =
            try_start(set, clock_wait_ms, failure, detail);
        ASSERT_TRUE(started.ok())
            << started.status().message() << ": " << detail;
        host_ = std::make_unique<GenerationHost>(std::move(started).value());
    }
    Result<GenerationHost> try_start(const TagSet& set,
                                     std::uint32_t clock_wait_ms,
                                     HostStartFailure& failure,
                                     std::string& detail) {
        return GenerationHost::start(
            set,
            {.base_dir = base().string(),
             .tagd_uid = uid(),
             .retain_dir = retain_.string(),
             .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS,
             .retain_file_ops = &ops_,
             .clock_wait_ms = clock_wait_ms,
             .clock_wait_pause =
                 [this](std::int64_t timeout_ns) {
                     pauses_.push_back(timeout_ns);
                     // A pause takes its whole timeout, unless the test
                     // makes it end early.
                     ops_.advance_mono(pause_takes_ns_ > 0 ? pause_takes_ns_
                                                           : timeout_ns);
                     return stop_at_ != 0 && pauses_.size() == stop_at_;
                 },
             .alive_period_ns = MONO_PERIOD},
            detail, failure);
    }
    [[nodiscard]] const std::vector<std::int64_t>& pauses() const {
        return pauses_;
    }
    void stop_at_pause(std::size_t number) { stop_at_ = number; }
    // Every pause ends after `took_ns` (> 0), whatever it was asked.
    void pauses_take(std::int64_t took_ns) { pause_takes_ns_ = took_ns; }
    void stop_host() { host_.reset(); }
    [[nodiscard]] GenerationHost& host() { return *host_; }

    // One check at `now` (CLOCK_MONOTONIC) with the clocks `clock`, then
    // what the writer finished.
    CheckReport round(std::int64_t now, const RetainClockSample& clock) {
        last_check_ = now;
        ops_.set_clock(clock);
        CheckReport report = host_->check(now);
        const CheckReport written = host_->wait_retained_written();
        report.retain_problems.insert(report.retain_problems.end(),
                                      written.retain_problems.begin(),
                                      written.retain_problems.end());
        return report;
    }

    // A time for the next check on CLOCK_MONOTONIC: now, but at least the
    // alive file's period after the last check, so that a fast machine
    // cannot make the next write not due yet.
    [[nodiscard]] std::int64_t next_check() const {
        return std::max(scada::monotonic_ns(), last_check_ + MONO_PERIOD);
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
                                .retain_clock = [clock] { return clock; },
                                .retain_final_wait_ns = FINAL_WAIT},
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

    // `feeder` attached, restored plant.level BAD and beats.
    [[nodiscard]] static ::testing::AssertionResult restored_bad(
        Attachment* feeder) {
        if (feeder == nullptr) {
            return ::testing::AssertionFailure() << "no attach";
        }
        if (quality_of(*feeder, "plant.level") != SCADA_QUALITY_BAD ||
            feeder->heartbeat() != SCADA_OK) {
            return ::testing::AssertionFailure() << "not restored BAD";
        }
        return ::testing::AssertionSuccess();
    }

    // scada-tagd started on the tag set with plant.extra added, in
    // generation 2.
    [[nodiscard]] ::testing::AssertionResult started_on_a_changed_set() {
        TagSet changed = retained_set();
        changed.tags.push_back(
            {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
        start(changed);
        if (host_ == nullptr || host().generation() != 2U) {
            return ::testing::AssertionFailure() << "not in generation 2";
        }
        return ::testing::AssertionSuccess();
    }

    // The entry of io on disk has the stamp `stamp` and TRIPPED.
    [[nodiscard]] ::testing::AssertionResult io_frozen_at(
        const RetainStamp& stamp) const {
        const AliveFile file = on_disk();
        const AliveEntry* entry = find_alive(file, "io");
        if (entry == nullptr) {
            return ::testing::AssertionFailure() << "no entry of io";
        }
        if (!(entry->stamp == stamp) || !entry->tripped) {
            return ::testing::AssertionFailure()
                   << "io stamped " << entry->stamp.written_time_ns
                   << (entry->tripped ? ", TRIPPED" : ", not TRIPPED");
        }
        return ::testing::AssertionSuccess();
    }

    // An alive file of one entry, `process` seen alive at `stamp`.
    void write_alive_entry(std::string_view process, const RetainStamp& stamp,
                           bool tripped = false) const {
        AliveFile file;
        file.written = stamp;
        file.entries = {{std::string(process), stamp, tripped}};
        write_alive(file);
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

    // io's retain file, damaged in place: its check sum no longer fits.
    void damage_values() const {
        const std::filesystem::path file = retain_ / "io.bin";
        const auto size = std::filesystem::file_size(file);
        std::fstream bytes(file,
                           std::ios::in | std::ios::out | std::ios::binary);
        ASSERT_TRUE(bytes.good());
        bytes.seekp(static_cast<std::streamoff>(size - 1));
        bytes.put('\x5a');
        ASSERT_TRUE(bytes.good());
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
    [[nodiscard]] const std::filesystem::path& retain_dir() const {
        return retain_;
    }

private:
    std::filesystem::path retain_;
    TestOps ops_;
    std::unique_ptr<GenerationHost> host_;
    std::vector<std::int64_t> pauses_;
    std::size_t stop_at_ = 0;
    std::int64_t pause_takes_ns_ = 0;
    std::int64_t last_check_ = 0;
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
    write_alive_entry("io", stamp_at(0));
    start(retained_set());
    // io was last seen alive two hours ago: BAD under one hour.
    const Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(quality_of(*feeder, "plant.level"), SCADA_QUALITY_BAD);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now, at(2 * AN_HOUR)));
    AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    // Frozen at the last sight without TRIPPED (decision D-171).
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(0));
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
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(2 * AN_HOUR + PERIOD));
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

// Review of PR 209, item 1: io restarts while scada-tagd is down and
// restores BAD; scada-tagd then starts on a changed tag set. Nothing is
// stamped at the switch, and io, still alive in the retired generation, is
// stamped there only with TRIPPED: its stamp stays, so io restores BAD again
// in the new generation.
TEST_F(AliveKeeper, ARestoreBadBeforeAGenerationChangeStaysBadAfterIt) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        static_cast<void>(round(scada::monotonic_ns(), at(1)));
    }
    ASSERT_EQ(stamp_of("io"), stamp_at(1));
    stop_host();
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    Attached restarted =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(restarted, nullptr);
    ASSERT_EQ(quality_of(*restarted, "plant.level"), SCADA_QUALITY_BAD);
    ops().set_clock(at(2 * AN_HOUR));
    TagSet changed = retained_set();
    changed.tags.push_back(
        {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
    start(changed);
    ASSERT_EQ(host().generation(), 2U);
    EXPECT_EQ(stamp_of("io"), stamp_at(1));  // nothing stamped at the switch
    static_cast<void>(round(scada::monotonic_ns(), at(2 * AN_HOUR + 1)));
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(1));
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    EXPECT_EQ(stamp_of("tagd"), stamp_at(2 * AN_HOUR + 1));
    restarted.reset();
    const Attached moved =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR + 2));
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(quality_of(*moved, "plant.level"), SCADA_QUALITY_BAD);
}

// Review of PR 209, item 1: the C++ reviewer's repro, under the lead's
// ruling. scada-tagd is down while io restarts and restores BAD; it then
// starts on a changed tag set, and io moves to the new generation a moment
// later: the value two hours old stays BAD under a bound of one hour.
TEST_F(AliveKeeper, ReviewReproTrippedAcrossASwitchAfterATagdRestart) {
    write_values(stamp_at(0));
    write_alive_entry("io", stamp_at(0));
    start(retained_set());
    stop_host();  // scada-tagd is down
    Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_TRUE(restored_bad(feeder.get()));
    ops().set_clock(at(2 * AN_HOUR + A_SECOND));
    ASSERT_TRUE(started_on_a_changed_set());
    EXPECT_EQ(stamp_of("io"), stamp_at(0));  // nothing stamped at the switch
    static_cast<void>(
        round(scada::monotonic_ns(), at(2 * AN_HOUR + 2 * A_SECOND)));
    EXPECT_TRUE(io_frozen_at(stamp_at(0)));
    // io stops in generation 1 and starts in generation 2 a moment later.
    feeder.reset();
    constexpr int CHECKS = 20;
    for (int i = 1; i <= CHECKS; ++i) {
        static_cast<void>(
            round(scada::monotonic_ns(), at(2 * AN_HOUR + (2 + i) * A_SECOND)));
    }
    const Attached next = attached("io", {{"plant.level", AN_HOUR}},
                                   at(2 * AN_HOUR + 30 * A_SECOND));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(quality_of(*next, "plant.level"), SCADA_QUALITY_BAD)
        << "a value two hours old restored as UNCERTAIN under a 1 h bound";
}

// Review of PR 209, item 1, at a clean stop: io restarted since the last
// check and restored BAD; the stop judges it again and does not stamp it
// as the last check saw it.
TEST_F(AliveKeeper, ACleanStopAfterARestoreBadDoesNotStampTheProcess) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        static_cast<void>(round(scada::monotonic_ns(), at(1)));
    }
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    Attached restarted =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(restarted, nullptr);
    ASSERT_EQ(quality_of(*restarted, "plant.level"), SCADA_QUALITY_BAD);
    ops().set_clock(at(2 * AN_HOUR));
    static_cast<void>(host().flush_retained());
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(1));
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    stop_host();
    TagSet changed = retained_set();
    changed.tags.push_back(
        {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
    start(changed);
    restarted.reset();
    const Attached moved =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR + 2));
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(quality_of(*moved, "plant.level"), SCADA_QUALITY_BAD);
}

// Review of PR 209, item 2: after a boot without a synchronised clock, a
// later boot with one judges the values on the stamp frozen before, not on
// the age of their file.
TEST_F(AliveKeeper, ABootWithoutASynchronisedClockFreezesTheStampForTheNext) {
    write_values(stamp_at(-3 * AN_HOUR));  // a quiet owner: an old file
    write_alive_entry("io", stamp_at(0));
    constexpr std::uint8_t UNSYNCED_BOOT = 0x32;
    constexpr std::uint8_t SYNCED_BOOT = 0x33;
    constexpr std::int64_t TEN_MINUTES = 600 * A_SECOND;
    ops().set_clock(in_boot(UNSYNCED_BOOT, A_SECOND, false));
    start(retained_set());
    {
        const Attached feeder =
            attached("io", {{"plant.level", AN_HOUR}},
                     in_boot(UNSYNCED_BOOT, A_SECOND, false));
        ASSERT_NE(feeder, nullptr);
        ASSERT_EQ(quality_of(*feeder, "plant.level"), SCADA_QUALITY_BAD);
        static_cast<void>(round(scada::monotonic_ns(),
                                in_boot(UNSYNCED_BOOT, A_SECOND, false)));
    }
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(0));
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    // Ten minutes after the last sight without TRIPPED, the file over three
    // hours old: the frozen stamp decides.
    const Attached next = attached("io", {{"plant.level", AN_HOUR}},
                                   in_boot(SYNCED_BOOT, TEN_MINUTES, true));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(quality_of(*next, "plant.level"), SCADA_QUALITY_UNCERTAIN);
}

// Review of PR 209, item 3: a record restored BAD that the keeper cannot
// place, because a retain file it looked at was damaged, counts as TRIPPED.
TEST_F(AliveKeeper, ABadRestoreTheKeeperCannotPlaceCountsAsTripped) {
    write_alive_entry("io", stamp_at(0));
    start(retained_set());  // no file of io yet: the keeper has no value
    write_values(stamp_at(0));
    const Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(quality_of(*feeder, "plant.level"), SCADA_QUALITY_BAD);
    damage_values();
    static_cast<void>(round(scada::monotonic_ns(), at(2 * AN_HOUR)));
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_TRUE(find_alive(file, "io")->tripped);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(0));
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

// Review of PR 209, item 8: the rules that had no test.

// Mutant K04 of the review: a record restored BAD that no file holds, after
// a look that read every file, is a value its owner marked bad (D-45): the
// keeper forgets it, and it does not make the process TRIPPED.
TEST_F(AliveKeeper, ABadRestoreThatNoFileHoldsIsNotTripped) {
    write_alive_entry("io", stamp_at(0));
    start(retained_set());  // no file of io yet: the keeper has no value
    write_values(stamp_at(0));
    const Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(quality_of(*feeder, "plant.level"), SCADA_QUALITY_BAD);
    // The file now holds another value: none holds the restored one.
    std::filesystem::remove(retain_dir() / "io.bin");
    static_cast<void>(round(scada::monotonic_ns(), at(2 * AN_HOUR)));
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_FALSE(find_alive(file, "io")->tripped);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(2 * AN_HOUR));
}

// A stop at which the writer did not finish the owner files within its
// bound does not stamp anything nor write the alive file.
TEST_F(AliveKeeper, NoAliveWriteAtAStopWhoseOwnerFilesReachedTheBound) {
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
    ops().hang_retain(true);
    ops().set_clock(at(3));
    const CheckReport report = host().flush_retained();
    EXPECT_TRUE(report.retain_writer_bound_reached);
    ops().hang_retain(false);
    static_cast<void>(host().wait_retained_written());
    const std::vector<std::string> renamed = ops().renamed();
    // io.bin, once released; no alive file after it.
    EXPECT_EQ(std::vector<std::string>(
                  renamed.begin() + static_cast<std::ptrdiff_t>(before),
                  renamed.end()),
              std::vector<std::string>{"io.bin"});
    EXPECT_EQ(stamp_of("io"), stamp_at(1));
}

// A refused alive file is reported at the first check, and the table
// starts empty.
TEST_F(AliveKeeper, ARefusedAliveFileIsReportedAtTheFirstCheck) {
    {
        std::ofstream damaged(retain_dir() / ".alive",
                              std::ios::binary | std::ios::trunc);
        damaged << "not an alive file";
    }
    start(retained_set());
    const CheckReport report = round(scada::monotonic_ns(), at(1));
    EXPECT_EQ(std::ranges::count_if(
                  report.retain_problems,
                  [](const RetainProblem& problem) {
                      return problem.kind == RetainProblemKind::FILE_REJECTED &&
                             problem.subject == ".alive";
                  }),
              1);
    EXPECT_EQ(stamp_of("io"), std::nullopt);
    EXPECT_EQ(stamp_of("tagd"), stamp_at(1));
}

// A `tags` region that was ready and then disappears, while the `proc`
// region still reads alive: the process is no longer stamped.
TEST_F(AliveKeeper, AReadyRegionThatDisappearsStopsTheStamps) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        static_cast<void>(round(scada::monotonic_ns(), at(1)));
    }
    ASSERT_EQ(stamp_of("io"), stamp_at(1));
    const std::int64_t now = next_check();
    leave_as_killed("io", now);
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    static_cast<void>(round(now, at(AN_HOUR)));
    EXPECT_EQ(stamp_of("io"), stamp_at(1));
    EXPECT_EQ(stamp_of("tagd"), stamp_at(AN_HOUR));
}

// A process alive in a retired generation, its region ready there and
// nothing restored BAD, is stamped with the clocks of the check.
TEST_F(AliveKeeper, AProcessAliveInARetiredGenerationIsStamped) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    stop_host();
    TagSet changed = retained_set();
    changed.tags.push_back(
        {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
    ops().set_clock(at(AN_HOUR));
    start(changed);
    ASSERT_EQ(host().generation(), 2U);
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR + 1)));
    const AliveFile file = on_disk();
    ASSERT_NE(find_alive(file, "io"), nullptr);
    EXPECT_EQ(find_alive(file, "io")->stamp, stamp_at(AN_HOUR + 1));
    EXPECT_FALSE(find_alive(file, "io")->tripped);
}

// A process in a retired generation only is kept while that generation
// is watched; it is dropped once no watched generation lists it.
TEST_F(AliveKeeper, AProcessOnlyInARetiredGenerationIsKept) {
    start(retained_set());
    const Attached reader = attached("web");
    ASSERT_NE(reader, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    ASSERT_EQ(stamp_of("web"), stamp_at(1));
    stop_host();
    TagSet changed = retained_set();
    std::erase_if(changed.processes, [](const ProcessDefinition& process) {
        return process.name == "web";
    });
    changed.queues.clear();  // each of them names web
    start(changed);
    ASSERT_EQ(host().generation(), 2U);
    static_cast<void>(round(scada::monotonic_ns(), at(2)));
    // web is still alive in generation 1: stamped there.
    EXPECT_EQ(stamp_of("web"), stamp_at(2));
}

// Re-check of PR 209, item 1, kept on the safe side (decision D-171, tag
// database contract 12): scada-tagd is down 10 minutes, starts on a changed
// tag set, and io attaches to the new generation before scada-tagd's first
// alive write. io judges on its last stamp, 10 minutes old against a bound
// of 5 minutes: BAD, with the value kept on file. No stamp at the switch
// would make it younger.
TEST_F(AliveKeeper,
       AnAttachBeforeTheFirstAliveWriteAfterASwitchJudgesTheOldStamp) {
    constexpr std::int64_t FIVE_MINUTES = 300 * A_SECOND;
    constexpr std::int64_t TEN_MINUTES = 2 * FIVE_MINUTES;
    write_values(stamp_at(0));
    start(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    ASSERT_EQ(stamp_of("io"), stamp_at(1));
    stop_host();  // scada-tagd is down; io runs on
    ops().set_clock(at(TEN_MINUTES));
    ASSERT_TRUE(started_on_a_changed_set());
    ASSERT_EQ(stamp_of("io"), stamp_at(1));  // no write yet
    feeder.reset();
    const Attached moved =
        attached("io", {{"plant.level", FIVE_MINUTES}}, at(TEN_MINUTES + 1));
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(quality_of(*moved, "plant.level"), SCADA_QUALITY_BAD);
    ASSERT_EQ(moved->heartbeat(), SCADA_OK);
    static_cast<void>(round(scada::monotonic_ns(), at(TEN_MINUTES + 2)));
    const Fd directory = scada::tag::testing::open_directory(retain_dir());
    std::string detail;
    const Result<RetainFile> kept =
        read_retain_file(directory.get(), "io.bin", uid(), detail);
    ASSERT_TRUE(kept.ok()) << detail;
    ASSERT_EQ(kept.value().values.size(), 1U);
    EXPECT_EQ(kept.value().values.front().value, LEVEL);
}

// Mutant K04m of the re-check: what the owner marked bad in one read is
// forgotten for that read only. A later restore of the same tag BAD, from a
// file that holds it again, makes the process TRIPPED.
TEST_F(AliveKeeper, ATagMarkedBadEarlierDoesNotHideALaterBadRestore) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        ASSERT_EQ(feeder->resolve("plant.level", handle), SCADA_OK);
        scada_value value{};
        value.type = SCADA_TYPE_UINT64;
        value.quality = SCADA_QUALITY_BAD;
        value.value = LEVEL;
        ASSERT_EQ(feeder->write(handle, value), SCADA_OK);
        ASSERT_EQ(feeder->heartbeat(), SCADA_OK);
        static_cast<void>(round(scada::monotonic_ns(), at(1)));
    }
    ASSERT_EQ(stamp_of("io"), stamp_at(1));
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    write_values(stamp_at(0));  // a file holds the value again
    const Attached next =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_TRUE(restored_bad(next.get()));
    static_cast<void>(round(next_check(), at(2 * AN_HOUR)));
    EXPECT_TRUE(io_frozen_at(stamp_at(1)));
}

// Mutant K14m of the re-check: a process alive in a retired generation
// whose `tags` region is not there is not stamped.
TEST_F(AliveKeeper, AProcessInARetiredGenerationWithoutItsRegionIsNotStamped) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    stop_host();
    ops().set_clock(at(AN_HOUR));
    ASSERT_TRUE(started_on_a_changed_set());
    std::filesystem::remove(generation_dir(1) / tags_region_name("io"));
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR + 1)));
    EXPECT_EQ(stamp_of("io"), stamp_at(1));
    EXPECT_EQ(stamp_of("tagd"), stamp_at(AN_HOUR + 1));
}

// Mutant K14r of the re-check: in a retired generation a process is judged
// on its own owners only. io restored BAD there; web, alive beside it, is
// stamped without TRIPPED.
TEST_F(AliveKeeper, InARetiredGenerationOnlyTheOwnersOfTheProcessCount) {
    write_values(stamp_at(0));
    write_alive_entry("io", stamp_at(0));
    start(retained_set());
    stop_host();
    const Attached feeder =
        attached("io", {{"plant.level", AN_HOUR}}, at(2 * AN_HOUR));
    ASSERT_TRUE(restored_bad(feeder.get()));
    const Attached reader = attached("web");
    ASSERT_NE(reader, nullptr);
    ops().set_clock(at(2 * AN_HOUR));
    ASSERT_TRUE(started_on_a_changed_set());
    static_cast<void>(round(scada::monotonic_ns(), at(2 * AN_HOUR + 1)));
    EXPECT_TRUE(io_frozen_at(stamp_at(0)));
    const AliveFile file = on_disk();
    const AliveEntry* web = find_alive(file, "web");
    ASSERT_NE(web, nullptr);
    EXPECT_EQ(web->stamp, stamp_at(2 * AN_HOUR + 1));
    EXPECT_FALSE(web->tripped);
}

// Mutant K29c of the re-check: the stop judges the readiness again. io was
// stamped at the last check; its `tags` region is gone at the stop, so the
// stop does not stamp it.
TEST_F(AliveKeeper, AStopDoesNotStampAProcessWhoseRegionIsGone) {
    write_values(stamp_at(0));
    start(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        static_cast<void>(round(scada::monotonic_ns(), at(1)));
    }
    ASSERT_EQ(stamp_of("io"), stamp_at(1));
    leave_as_killed("io", scada::monotonic_ns());
    std::filesystem::remove(generation_dir() / tags_region_name("io"));
    ops().set_clock(at(AN_HOUR));
    static_cast<void>(host().flush_retained());
    EXPECT_EQ(stamp_of("io"), stamp_at(1));
}

// Mutant K42 of the re-check: a process the last check stamped in a
// retired generation is stamped again at the stop while it is ready there,
// and not once its region there is gone.
TEST_F(AliveKeeper, AStopStampsAProcessOfARetiredGenerationOnlyWhileReady) {
    start(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    static_cast<void>(round(scada::monotonic_ns(), at(1)));
    stop_host();
    ops().set_clock(at(AN_HOUR));
    ASSERT_TRUE(started_on_a_changed_set());
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR + 1)));
    ASSERT_EQ(stamp_of("io"), stamp_at(AN_HOUR + 1));
    ops().set_clock(at(AN_HOUR + 2));
    static_cast<void>(host().flush_retained());
    EXPECT_EQ(stamp_of("io"), stamp_at(AN_HOUR + 2));
    // Started again on the same set: generation 2 again, 1 still retired.
    stop_host();
    ops().set_clock(at(AN_HOUR + A_SECOND));
    ASSERT_TRUE(started_on_a_changed_set());
    static_cast<void>(round(scada::monotonic_ns(), at(AN_HOUR + A_SECOND + 1)));
    ASSERT_EQ(stamp_of("io"), stamp_at(AN_HOUR + A_SECOND + 1));
    std::filesystem::remove(generation_dir(1) / tags_region_name("io"));
    ops().set_clock(at(AN_HOUR + 2 * A_SECOND));
    static_cast<void>(host().flush_retained());
    EXPECT_EQ(stamp_of("io"), stamp_at(AN_HOUR + A_SECOND + 1));
}

// Contract 1.2, section 3.4: the wait for the clock at the first start in
// a boot. The pauses take no real time; the wait is bounded on the test's
// monotonic clock, which each pause moves by its timeout.
TEST_F(AliveKeeper, AFirstStartWithoutASynchronisedClockWaitsAtMostTheBound) {
    ops().set_clock(at(0, false));
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    const ClockWait& wait = host().clock_wait();
    EXPECT_TRUE(wait.waited);
    EXPECT_FALSE(wait.synced);
    EXPECT_FALSE(wait.stopped);
    EXPECT_EQ(wait.waited_ms, std::int64_t{DEFAULT_CLOCK_WAIT_MS});
    EXPECT_EQ(pauses().size(), DEFAULT_CLOCK_WAIT_MS / 100);
    EXPECT_TRUE(std::ranges::all_of(pauses(), [](std::int64_t pause) {
        return pause == CLOCK_WAIT_POLL_NS;
    }));
}

// Review of PR 209, item 5: the unit allows a start 90 s.
TEST_F(AliveKeeper, AWaitLongerThanTheLargestIsTakenAsTheLargest) {
    ops().set_clock(at(0, false));
    constexpr std::uint32_t TEN_TIMES = 10;
    start(retained_set(), TEN_TIMES * MAX_CLOCK_WAIT_MS);
    EXPECT_EQ(host().clock_wait().waited_ms, std::int64_t{MAX_CLOCK_WAIT_MS});
    EXPECT_EQ(MAX_CLOCK_WAIT_MS, 60'000U);
}

TEST_F(AliveKeeper, TheWaitEndsWhenTheClockIsSynchronised) {
    ops().queue_clocks({at(0, false), at(0, false)});
    ops().set_clock(at(0, true));
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    const ClockWait& wait = host().clock_wait();
    EXPECT_TRUE(wait.waited);
    EXPECT_TRUE(wait.synced);
    // Two looks without it, the first before any pause: two pauses.
    EXPECT_EQ(pauses().size(), 2U);
    EXPECT_EQ(wait.waited_ms, 2 * CLOCK_WAIT_POLL_NS / 1'000'000);
}

// Review of PR 209, item 6: a stop ends the wait and the start; nothing is
// created.
TEST_F(AliveKeeper, AStopEndsTheWaitAndTheStart) {
    ops().set_clock(at(0, false));
    stop_at_pause(3);
    HostStartFailure failure = HostStartFailure::NONE;
    std::string detail;
    const Result<GenerationHost> started =
        try_start(retained_set(), DEFAULT_CLOCK_WAIT_MS, failure, detail);
    EXPECT_FALSE(started.ok());
    EXPECT_EQ(failure, HostStartFailure::STOPPED);
    EXPECT_EQ(pauses().size(), 3U);
    EXPECT_FALSE(std::filesystem::exists(base() / "current"));
}

// Re-check of PR 209, item 3: a pause that ends at once, as a sigtimedwait
// that keeps failing, does not end the wait early; the bound is on the
// monotonic clock.
TEST_F(AliveKeeper, APauseThatEndsAtOnceDoesNotShortenTheWait) {
    ops().set_clock(at(0, false));
    constexpr std::int64_t A_MILLISECOND = 1'000'000;
    pauses_take(A_MILLISECOND);
    const std::int64_t began = ops().now_mono_ns();
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    const ClockWait& wait = host().clock_wait();
    EXPECT_FALSE(wait.synced);
    EXPECT_EQ(wait.waited_ms, std::int64_t{DEFAULT_CLOCK_WAIT_MS});
    EXPECT_EQ(ops().now_mono_ns() - began,
              std::int64_t{DEFAULT_CLOCK_WAIT_MS} * A_MILLISECOND);
    EXPECT_EQ(pauses().size(), std::size_t{DEFAULT_CLOCK_WAIT_MS});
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

// Notes of the review of PR 209: an alive file that is refused does not
// make a later start in the same boot wait again; the generation in the
// base directory, which no boot outlives, says scada-tagd ran.
TEST_F(AliveKeeper, NoWaitAgainInTheBootAfterARefusedAliveFile) {
    ops().set_clock(at(0, false));
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    ASSERT_TRUE(host().clock_wait().waited);
    stop_host();
    {
        std::ofstream damaged(retain_dir() / ".alive",
                              std::ios::binary | std::ios::trunc);
        damaged << "not an alive file";
    }
    const std::size_t before = pauses().size();
    start(retained_set(), DEFAULT_CLOCK_WAIT_MS);
    EXPECT_FALSE(host().clock_wait().waited);
    EXPECT_EQ(pauses().size(), before);
}

}  // namespace
