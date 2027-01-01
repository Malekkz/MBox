// Unit tests for the side of scada-tagd in retained values and retired
// generations (contract, sections 11.3 and 12; decision D-45), through
// GenerationHost: when a retain file is written and with what, the FINAL
// file of an owner that left a retired generation, and the removal of
// that generation, also with an observer still in it.

#include "retain_keeper.h"
#include "attach_fixture.h"
#include "attachment.h"
#include "layout.h"
#include "queue.h"
#include "region_file.h"
#include "retain_file.h"
#include "shared_memory.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/handle.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {

// Later than the once-a-second look of PeerRegions.
constexpr std::int64_t LOOK_AGAIN_NS = 2'000'000'000;

using namespace scada::tag;
using scada::Fd;
using scada::Result;
using Attached = std::unique_ptr<Attachment>;

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t INTERVAL_NS =
    std::int64_t{DEFAULT_RETAIN_INTERVAL_MS} * NS_PER_MS;
// Decision D-62: at the default check of 250 ms, a file written at a check
// may be written again GATE_CHECKS checks later.
constexpr std::int64_t CHECK_NS = 250 * NS_PER_MS;
constexpr std::int64_t GATE_CHECKS = 2;
constexpr std::int64_t GATE_NS = GATE_CHECKS * CHECK_NS;
constexpr std::int64_t RETIRED_TIMEOUT_NS =
    std::int64_t{RETIRED_GENERATION_TIMEOUT_MS} * NS_PER_MS;
constexpr mode_t RETAIN_DIR_MODE = 02750;
// Values the tests write and expect back; only their difference matters.
constexpr std::uint64_t VALUE_5 = 5;
constexpr std::uint64_t VALUE_6 = 6;
constexpr std::uint64_t VALUE_7 = 7;
constexpr std::uint64_t VALUE_8 = 8;
constexpr std::uint64_t VALUE_9 = 9;

class Keeper : public scada::tag::testing::AttachFixture {
protected:
    void SetUp() override {
        AttachFixture::SetUp();
        retain_ = root() / "retain";
        ASSERT_EQ(
            ::mkdir(retain_.c_str(), scada::tag::testing::PRIVATE_DIR_MODE), 0);
        ASSERT_EQ(::chmod(retain_.c_str(), RETAIN_DIR_MODE), 0);
        use_retain_dir(retain_.string());
    }

    // `io` owns plant.level (retain), plant.mode (retain_now) and
    // plant.count (not retained).
    // `count` events posted by `producer` to events.io are accepted.
    static ::testing::AssertionResult posts_events(Attachment& producer,
                                                   std::uint64_t count) {
        std::unique_ptr<Queue> events;
        if (Queue::open(producer, "events.io", events) != SCADA_OK) {
            return ::testing::AssertionFailure() << "cannot open events.io";
        }
        for (std::uint64_t i = 0; i < count; ++i) {
            const scada_event_record record = system_event();
            if (const int code =
                    events->post(std::as_bytes(std::span(&record, 1)));
                code != SCADA_OK) {
                return ::testing::AssertionFailure()
                       << "post " << i << " returned " << code;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // In the current generation, `web` attaches first and finds nothing
    // skipped, and the first event `io` posts has id 0.
    [[nodiscard]] ::testing::AssertionResult first_event_has_id_zero() {
        const Attached reader = attached("web");
        const Attached feeder = attached("io");
        if (reader == nullptr || feeder == nullptr) {
            return ::testing::AssertionFailure() << "no attach";
        }
        std::unique_ptr<Queue> taker;
        if (Queue::open(*reader, "events.io", taker) != SCADA_OK) {
            return ::testing::AssertionFailure() << "cannot open events.io";
        }
        if (taker->stats().skipped != 0) {
            return ::testing::AssertionFailure() << "records skipped";
        }
        if (const ::testing::AssertionResult posted = posts_events(*feeder, 1);
            !posted) {
            return posted;
        }
        static_cast<void>(reader->peers().refresh(
            reader->directory(), scada::monotonic_ns() + LOOK_AGAIN_NS));
        scada_event_record taken{};
        if (const int code =
                taker->next(std::as_writable_bytes(std::span(&taken, 1)), 0);
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "next returned " << code;
        }
        if (taken.seq != 0) {
            return ::testing::AssertionFailure() << "id " << taken.seq;
        }
        return ::testing::AssertionSuccess();
    }

    static scada_event_record system_event() {
        scada_event_record record{};
        record.kind = SCADA_EVENT_SYSTEM;
        record.source_handle = SCADA_INVALID_HANDLE;
        return record;
    }

    [[nodiscard]] static TagSet retained_set() {
        TagSet set = tag_set();
        set.tags = {
            {.name = "plant.level",
             .owner = "io",
             .type = TagType::FLOAT64,
             .retain = true},
            {.name = "plant.mode",
             .owner = "io",
             .type = TagType::INT64,
             .retain = true,
             .retain_now = true},
            {.name = "plant.count", .owner = "io", .type = TagType::UINT64}};
        return set;
    }

    // `retained_set` with one tag more: another config hash, so a host
    // started with it builds the next generation.
    [[nodiscard]] static TagSet changed_set() {
        TagSet set = retained_set();
        set.tags.push_back(
            {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
        return set;
    }

    [[nodiscard]] AttachOptions options() const {
        return {.base_dir = base().string(),
                .retain_dir = retain_.string(),
                .tagd_uid = uid()};
    }

    [[nodiscard]] Attached attached(std::string_view process) const {
        std::string detail;
        Result<Attached> result =
            Attachment::attach(process, options(), detail);
        EXPECT_TRUE(result.ok()) << result.status().message() << ": " << detail;
        return result.ok() ? std::move(result).value() : nullptr;
    }

    [[nodiscard]] Attached observer() const {
        std::string detail;
        Result<Attached> result = Attachment::observe(options(), detail);
        EXPECT_TRUE(result.ok()) << result.status().message() << ": " << detail;
        return result.ok() ? std::move(result).value() : nullptr;
    }

    static void write(Attachment& feeder, std::string_view name,
                      std::uint8_t type, std::uint64_t value,
                      std::uint8_t quality = SCADA_QUALITY_GOOD) {
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        ASSERT_EQ(feeder.resolve(name, handle), SCADA_OK);
        scada_value written{};
        written.type = type;
        written.quality = quality;
        written.value = value;
        written.source_time_ns = static_cast<std::int64_t>(value) + 1;
        ASSERT_EQ(feeder.write(handle, written), SCADA_OK);
    }

    [[nodiscard]] static std::uint64_t read(Attachment& process,
                                            std::string_view name) {
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        EXPECT_EQ(process.resolve(name, handle), SCADA_OK);
        scada_value value{};
        EXPECT_EQ(process.read(handle, value), SCADA_OK);
        return value.value;
    }

    // True if `owner` has a valid retain file.
    [[nodiscard]] bool has_file(std::string_view owner) const {
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        return read_retain_file(directory.get(), retain_file_name(owner), uid(),
                                detail)
            .ok();
    }

    // The retain file of `owner`; an empty one, with a failed expectation,
    // if there is no valid one.
    [[nodiscard]] RetainFile file_of(std::string_view owner) const {
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        Result<RetainFile> file = read_retain_file(
            directory.get(), retain_file_name(owner), uid(), detail);
        EXPECT_TRUE(file.ok()) << detail;
        return file.ok() ? std::move(file).value() : RetainFile{};
    }

    [[nodiscard]] static std::optional<std::uint64_t> value_in(
        const RetainFile& file, std::string_view name) {
        const RetainedValue* value = find_retained(file, name);
        return value != nullptr ? std::optional<std::uint64_t>(value->value)
                                : std::nullopt;
    }

    [[nodiscard]] const std::filesystem::path& retain() const {
        return retain_;
    }

    // How long `round` waits for the writer thread to finish the files a
    // check gave it, over as many of its bounded waits as that takes (#434).
    // A hang guard, not a performance target: a write is not expected to
    // take seconds, but a loaded runner's disk can stall one for longer
    // than the product's bound of RETAIN_WAIT_LIMIT (5 s), and the tests ask
    // what was written, not how fast.
    static constexpr std::chrono::seconds ROUND_HANG_GUARD{60};

    // One check at `now`, then the files the writer thread finished for it,
    // as one report: the writes of a check are reported at once. It waits
    // until the writer has finished them, also when a write takes longer
    // than RETAIN_WAIT_LIMIT: a WRITER_BOUND problem of a wait that a later
    // wait got past is left out. Only past ROUND_HANG_GUARD does the report
    // keep it, and `retain_writer_bound_reached`.
    [[nodiscard]] CheckReport round(std::int64_t now) {
        CheckReport report = host().check(now);
        const auto guard = std::chrono::steady_clock::now() + ROUND_HANG_GUARD;
        for (;;) {
            CheckReport written = host().wait_retained_written();
            if (!written.retain_writer_bound_reached ||
                std::chrono::steady_clock::now() >= guard) {
                add_written(report, written);
                return report;
            }
            std::erase_if(
                written.retain_problems, [](const RetainProblem& problem) {
                    return problem.kind == RetainProblemKind::WRITER_BOUND;
                });
            written.retain_writer_bound_reached = false;
            add_written(report, written);
        }
    }

    // One check at `now` and one bounded wait for the writer, as the loop
    // of scada-tagd makes them: a write longer than RETAIN_WAIT_LIMIT gives
    // a report with `retain_writer_bound_reached` and a WRITER_BOUND
    // problem.
    [[nodiscard]] CheckReport round_with_one_wait(std::int64_t now) {
        CheckReport report = host().check(now);
        add_written(report, host().wait_retained_written());
        return report;
    }

    // Adds to `report` what a wait for the writer reported.
    static void add_written(CheckReport& report, const CheckReport& written) {
        report.retain_written.insert(report.retain_written.end(),
                                     written.retain_written.begin(),
                                     written.retain_written.end());
        report.retain_problems.insert(report.retain_problems.end(),
                                      written.retain_problems.begin(),
                                      written.retain_problems.end());
        report.retain_files_removed.insert(report.retain_files_removed.end(),
                                           written.retain_files_removed.begin(),
                                           written.retain_files_removed.end());
        report.retain_writer_bound_reached =
            report.retain_writer_bound_reached ||
            written.retain_writer_bound_reached;
    }

    // Two rounds, at `now` and 1 ns later: a generation whose owners left is
    // removed at the check after the one that wrote their FINAL files.
    // Decision D-62: after a write at the check at `written_at`, the next
    // may come only GATE_CHECKS checks later. Runs the checks between, which
    // write nothing, and returns the round GATE_CHECKS checks later.
    [[nodiscard]] CheckReport round_after_the_gate(std::int64_t written_at) {
        for (std::int64_t i = 1; i < GATE_CHECKS; ++i) {
            EXPECT_TRUE(
                round(written_at + (i * CHECK_NS)).retain_written.empty());
        }
        return round(written_at + GATE_NS);
    }

    // Decision D-279, migration (m2): the first check of a keeper writes
    // every file it keeps again. Runs that check and one more, so that an
    // owner made dirty after them is written at the check a retain interval
    // after the time returned (D-62: the gate and the interval have passed).
    [[nodiscard]] std::int64_t migrated() {
        const std::int64_t now = scada::monotonic_ns();
        static_cast<void>(round(now));
        static_cast<void>(round(now + 1));
        return now;
    }

    // A retain file of `owner` holding only plant.level = `value`, stamped
    // in boot `boot` at `written` (CLOCK_REALTIME) and `boottime`.
    [[nodiscard]] ::testing::AssertionResult level_file(
        std::string_view owner, std::uint8_t boot, std::int64_t written,
        std::int64_t boottime, std::uint64_t value) const {
        RetainFile file;
        file.written_time_ns = written;
        file.boot_id.fill(boot);
        file.written_boottime_ns = boottime;
        file.values = {{"plant.level", TagType::FLOAT64, value, 0}};
        const Fd directory = scada::tag::testing::open_directory(retain_);
        std::string detail;
        if (!write_retain_file(directory.get(), owner, file, detail).ok()) {
            return ::testing::AssertionFailure() << detail;
        }
        return ::testing::AssertionSuccess();
    }

    // The problems of `kind` that `checks` rounds a retain interval apart
    // from `now` report.
    [[nodiscard]] std::vector<RetainProblem> problems_of(RetainProblemKind kind,
                                                         std::int64_t now,
                                                         int checks) {
        std::vector<RetainProblem> found;
        for (int i = 0; i < checks; ++i) {
            const CheckReport report = round(now + (i * INTERVAL_NS));
            std::ranges::copy_if(report.retain_problems,
                                 std::back_inserter(found),
                                 [kind](const RetainProblem& problem) {
                                     return problem.kind == kind;
                                 });
        }
        return found;
    }

    // The files the rounds of the D-62 gate after `now` write: a
    // retain_now change is written within it.
    [[nodiscard]] std::size_t writes_within_the_gate(std::int64_t now) {
        std::size_t written = 0;
        for (std::int64_t i = 1; i <= GATE_CHECKS; ++i) {
            written += round(now + (i * CHECK_NS)).retain_written.size();
        }
        return written;
    }

    [[nodiscard]] CheckReport two_rounds(std::int64_t now) {
        CheckReport report = round(now);
        const CheckReport second = round(now + 1);
        report.retain_written.insert(report.retain_written.end(),
                                     second.retain_written.begin(),
                                     second.retain_written.end());
        report.retired.insert(report.retired.end(), second.retired.begin(),
                              second.retired.end());
        return report;
    }

private:
    std::filesystem::path retain_;
};

TEST_F(Keeper, ARetainNowChangeIsWrittenAtTheNextCheck) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    // Nothing on file and nothing written yet: no file.
    EXPECT_TRUE(round(now).retain_written.empty());
    EXPECT_FALSE(has_file("io"));

    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    const CheckReport report = round(now + 1);
    ASSERT_EQ(report.retain_written.size(), 1U);
    EXPECT_EQ(report.retain_written[0].owner, "io");
    EXPECT_FALSE(report.retain_written[0].final);
    const RetainFile file = file_of("io");
    EXPECT_EQ(value_in(file, "plant.mode"), 2U);
    EXPECT_EQ(find_retained(file, "plant.mode")->source_time_ns, 3);
    EXPECT_FALSE(value_in(file, "plant.count").has_value());
    EXPECT_FALSE(file.final);
    EXPECT_EQ(file.source.generation, 1U);
    // No change: no write.
    EXPECT_TRUE(round(now + 2).retain_written.empty());
}

TEST_F(Keeper, AnOtherChangeWaitsForTheRetainInterval) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    // The first write of an owner is not held back.
    EXPECT_EQ(round(now).retain_written.size(), 1U);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    EXPECT_TRUE(round(now + INTERVAL_NS - 1).retain_written.empty());
    EXPECT_EQ(value_in(file_of("io"), "plant.level"), VALUE_5);
    EXPECT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
    EXPECT_EQ(value_in(file_of("io"), "plant.level"), VALUE_6);
}

// Decision D-45: a value the owner stored BAD is disowned; it leaves the
// file, and the tag starts again BAD with NOT_INIT.
TEST_F(Keeper, AValueTheOwnerMarkedBadIsRemovedFromTheFile) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_9, SCADA_QUALITY_BAD);
    // plant.mode is RETAIN_NOW: written as soon as the gate of D-62 lets it.
    EXPECT_EQ(round_after_the_gate(now).retain_written.size(), 1U);
    const RetainFile file = file_of("io");
    EXPECT_FALSE(value_in(file, "plant.mode").has_value());
    EXPECT_EQ(value_in(file, "plant.level"), VALUE_5);
}

TEST_F(Keeper, AfterGoodThenBadTheTagStartsAgainBadAndNotInit) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2, SCADA_QUALITY_BAD);
    drop_host();
    start_host(changed_set());
    feeder.reset();
    ASSERT_EQ(two_rounds(scada::monotonic_ns()).retired.size(), 1U);
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(again->resolve("plant.mode", handle), SCADA_OK);
    scada_value value{};
    ASSERT_EQ(again->read(handle, value), SCADA_OK);
    EXPECT_EQ(value.quality, SCADA_QUALITY_BAD);
    EXPECT_EQ(value.quality_flags, SCADA_FLAG_NOT_INIT);
}

// Re-check of PR #69: a restore that failed leaves the records NOT_INIT;
// that says nothing about the values on file, which must survive.
TEST_F(Keeper, AFailedRestoreDoesNotEraseTheValuesOnFile) {
    RetainFile kept;
    kept.values = {{"plant.level", TagType::FLOAT64, VALUE_5, 0},
                   {"plant.mode", TagType::INT64, 2, 0}};
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", kept, detail).ok());
    }
    start_host(retained_set());
    AttachOptions unusable = options();
    unusable.retain_dir = (root() / "no-such-directory").string();
    std::string detail;
    Result<Attached> feeder = Attachment::attach("io", unusable, detail);
    ASSERT_TRUE(feeder.ok()) << detail;
    ASSERT_EQ(feeder.value()->status().directory_unusable, 1U);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now));
    static_cast<void>(round(now + INTERVAL_NS));
    static_cast<void>(host().flush_retained());
    static_cast<void>(host().wait_retained_written());
    const RetainFile file = file_of("io");
    EXPECT_EQ(value_in(file, "plant.mode"), 2U);
    EXPECT_EQ(value_in(file, "plant.level"), VALUE_5);
}

TEST_F(Keeper, FlushWritesWhatChangedSinceTheLastWrite) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    ASSERT_EQ(round(scada::monotonic_ns()).retain_written.size(), 1U);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    // Not checked since: the flush reads the generation itself.
    EXPECT_EQ(host().flush_retained().retain_written.size(), 1U);
    EXPECT_EQ(value_in(file_of("io"), "plant.level"), VALUE_7);
    EXPECT_TRUE(host().flush_retained().retain_written.empty());
}

TEST_F(Keeper, AFileThatFailsItsChecksIsReportedOnceAndReplaced) {
    scada::tag::testing::touch(retain() / "io.bin");
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    const CheckReport first = round(now);
    ASSERT_EQ(first.retain_problems.size(), 1U);
    EXPECT_EQ(first.retain_problems[0].subject, "io.bin");
    EXPECT_TRUE(round(now + 1).retain_problems.empty());
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    EXPECT_EQ(round(now + 2).retain_written.size(), 1U);
    EXPECT_TRUE(has_file("io"));
}

TEST_F(Keeper, StaleTemporaryFilesAreRemovedAtStart) {
    scada::tag::testing::touch(retain() / ".tmp.io.bin.123");
    start_host(retained_set());
    EXPECT_TRUE(scada::tag::testing::names_in(retain()).empty());
}

TEST_F(Keeper, ARetainDirectoryWithTheWrongModeIsRefused) {
    ASSERT_EQ(::chmod(retain().c_str(), 0770), 0);
    std::string detail;
    EXPECT_EQ(GenerationHost::start(
                  retained_set(),
                  {.base_dir = base().string(),
                   .tagd_uid = uid(),
                   .retain_dir = retain().string(),
                   .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS},
                  detail)
                  .status()
                  .code(),
              scada::StatusCode::PERMISSION_DENIED);
}

// Conformance test 21, the side of scada-tagd: a value changed right before
// the change reaches the new generation.
TEST_F(Keeper,
       AnOwnerThatLeavesARetiredGenerationGetsItsFinalFileThenItIsRemoved) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    ASSERT_EQ(round(scada::monotonic_ns()).retain_written.size(), 1U);

    // scada-tagd restarts with a changed tag set while io runs.
    drop_host();
    start_host(changed_set());
    ASSERT_EQ(host().generation(), 2U);
    // Changed after the last write: only the FINAL file has it.
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 3);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    const std::int64_t now = scada::monotonic_ns();
    CheckReport report = round(now);
    EXPECT_TRUE(report.retired.empty());  // io is still in it
    EXPECT_TRUE(std::filesystem::exists(generation_dir(1)));
    EXPECT_FALSE(file_of("io").final);

    feeder.reset();  // detaches: state STOPPING, lock released
    report = round(now + 1);
    ASSERT_EQ(report.retain_written.size(), 1U);
    EXPECT_TRUE(report.retain_written[0].final);
    // Removed once the FINAL file is on disk, at the next check.
    EXPECT_TRUE(report.retired.empty());
    report = round(now + 2);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_EQ(report.retired[0].generation, 1U);
    EXPECT_TRUE(report.retired[0].removed);
    EXPECT_FALSE(report.retired[0].timed_out);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(file.source.generation, 1U);
    EXPECT_EQ(value_in(file, "plant.mode"), 3U);
    EXPECT_EQ(value_in(file, "plant.level"), VALUE_8);

    // io attaches to generation 2 and gets them back.
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->status().final_waits_expired, 0U);
    EXPECT_EQ(read(*again, "plant.mode"), 3U);
    EXPECT_EQ(read(*again, "plant.level"), VALUE_8);
    // The restored values are what is on file: nothing to write.
    EXPECT_TRUE(round(now + 3).retain_written.empty());
}

TEST_F(Keeper, AFinalFileStaysMarkedFinalWhenLaterValuesAreWritten) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    drop_host();
    start_host(changed_set());
    feeder.reset();
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(two_rounds(now).retired.size(), 1U);
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    write(*again, "plant.mode", SCADA_TYPE_INT64, 4);
    // The FINAL file was written at `now`; the rounds at now + 1 ns and
    // this one are the GATE_CHECKS checks of decision D-62.
    ASSERT_EQ(round(now + CHECK_NS).retain_written.size(), 1U);
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(file.source.generation, 1U);
    EXPECT_EQ(value_in(file, "plant.mode"), 4U);
}

TEST_F(Keeper,
       ARetiredGenerationIsRemovedAfterTheTimeoutWithAProcessStillInIt) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    drop_host();
    start_host(changed_set());
    const std::int64_t now = scada::monotonic_ns();
    // io keeps its heartbeat fresh by the clock of the check.
    EXPECT_TRUE(round(now).retired.empty());
    const CheckReport report = round(now + RETIRED_TIMEOUT_NS);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_TRUE(report.retired[0].removed);
    EXPECT_TRUE(report.retired[0].timed_out);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_5);
    // The process still has its mappings and is told to move on.
    EXPECT_EQ(feeder->heartbeat(), SCADA_E_RETIRING);
    EXPECT_EQ(read(*feeder, "plant.mode"), VALUE_5);
}

TEST_F(Keeper, ARetiredGenerationLeftBeforeTheStartIsFinishedAtTheFirstCheck) {
    start_host(retained_set());
    {
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    }
    // scada-tagd stopped before it read the change.
    drop_host();
    start_host(changed_set());
    const CheckReport report = two_rounds(scada::monotonic_ns());
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_6);
}

TEST_F(Keeper,
       AnOlderGenerationWithoutLiveProcessIsFinishedAtStartBeforeItIsRemoved) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    // Generation 2 replaces 1 while io is in it; scada-tagd stops at once.
    drop_host();
    start_host(changed_set());
    drop_host();
    feeder.reset();
    // Generation 3: generation 1 is neither current nor alive.
    TagSet third = changed_set();
    third.tags.push_back(
        {.name = "plant.third", .owner = "io", .type = TagType::BOOL});
    start_host(third);
    ASSERT_EQ(host().generation(), 3U);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(file.source.generation, 1U);
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_6);
    // The write at start is reported by the first check, which also
    // finishes generation 2.
    const CheckReport report = two_rounds(scada::monotonic_ns());
    EXPECT_FALSE(report.retain_written.empty());
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_EQ(report.retired[0].generation, 2U);
}

TEST_F(Keeper, WithoutARetainDirectoryARetiredGenerationIsStillRemoved) {
    use_retain_dir({});
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    drop_host();
    start_host(changed_set());
    const std::int64_t now = scada::monotonic_ns();
    EXPECT_TRUE(round(now).retired.empty());
    feeder.reset();
    EXPECT_EQ(round(now + 1).retired.size(), 1U);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    EXPECT_FALSE(has_file("io"));
}

// Contract 11.4: an observer holds no lock, so it does not keep a retired
// generation; it is told by scada_tag_status and observes again.
TEST_F(Keeper, AnObserverInARemovedGenerationIsToldAndObservesAgain) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_7);
    Attached watcher = observer();
    ASSERT_NE(watcher, nullptr);
    EXPECT_EQ(read(*watcher, "plant.mode"), VALUE_7);

    drop_host();
    start_host(changed_set());
    feeder.reset();
    ASSERT_EQ(two_rounds(scada::monotonic_ns()).retired.size(), 1U);
    ASSERT_FALSE(std::filesystem::exists(generation_dir(1)));

    // The header stays mapped: the observer sees RETIRING at once.
    EXPECT_EQ(watcher->status().state, GenerationState::RETIRING);
    // Its mapping of the removed region still reads.
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(watcher->resolve("plant.mode", handle), SCADA_OK);
    scada_value value{};
    EXPECT_EQ(watcher->read(handle, value), SCADA_OK);
    watcher.reset();
    const Attached again = observer();
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->status().generation, 2U);
}

// Review of PR #69, blocking 1: a generation finished at start must not
// write its FINAL file over newer values of a later generation that is
// still there.
TEST_F(Keeper, AFinalFileOfAnOlderGenerationNeverReplacesNewerValues) {
    start_host(retained_set());
    Attached first = attached("io");  // generation 1
    ASSERT_NE(first, nullptr);
    write(*first, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    drop_host();
    start_host(changed_set());  // generation 2; io is still in 1
    // A second io in generation 2; its wait for generation 1 runs out.
    const Attached second = attached("io");
    ASSERT_NE(second, nullptr);
    write(*second, "plant.mode", SCADA_TYPE_INT64, VALUE_9);
    static_cast<void>(round(scada::monotonic_ns()));
    ASSERT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_9);
    // scada-tagd stops, the process of generation 1 ends, and scada-tagd
    // starts with a third tag set while the one of generation 2 runs.
    drop_host();
    first.reset();
    TagSet third = changed_set();
    third.tags.push_back(
        {.name = "plant.third", .owner = "io", .type = TagType::BOOL});
    start_host(third);
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_9);
}

class ProcLock : public scada::tag::testing::TempDatabase {};

TEST_F(ProcLock, OnlyAMissingRegionOrAFreeLockReadsAsNotHeld) {
    const Fd directory = scada::tag::testing::open_directory(base());
    EXPECT_FALSE(proc_lock_held(directory.get(), "proc.none"));
    scada::tag::testing::touch(base() / "proc.free");
    EXPECT_FALSE(proc_lock_held(directory.get(), "proc.free"));
    const Fd held = scada::tag::testing::open_file(base() / "proc.free");
    ASSERT_EQ(::flock(held.get(), LOCK_EX | LOCK_NB), 0);
    EXPECT_TRUE(proc_lock_held(directory.get(), "proc.free"));
    // An error that is not "no such file" leaves it unknown: held.
    scada::tag::testing::touch(base() / "file");
    EXPECT_TRUE(proc_lock_held(directory.get(), "file/proc.x"));
}

}  // namespace

namespace {

constexpr std::int64_t HEARTBEAT_STALE_NS = std::int64_t{4000} * NS_PER_MS;

TEST_F(Keeper, AHungOwnerIsNotTakenAsLeftBeforeTheTimeoutAndItsFileIsNotFinal) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    drop_host();
    start_host(changed_set());
    const std::int64_t now = scada::monotonic_ns();
    // By the clock of the check its heartbeat is stale; it is RUNNING and
    // holds its lock, so it may write again.
    CheckReport report = round(now + HEARTBEAT_STALE_NS);
    EXPECT_TRUE(report.retired.empty());
    EXPECT_TRUE(std::ranges::none_of(
        report.retain_written,
        [](const RetainWrite& write) { return write.final; }));
    report = two_rounds(now + RETIRED_TIMEOUT_NS);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_TRUE(report.retired[0].timed_out);
    ASSERT_EQ(report.retired[0].still_attached.size(), 1U);
    EXPECT_EQ(report.retired[0].still_attached[0],
              "io (pid " + std::to_string(::getpid()) + ")");
    const RetainFile file = file_of("io");
    EXPECT_FALSE(file.final);
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_5);
}

TEST_F(Keeper, AnOwnerKilledMidWriteLeavesTheValueOnFile) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    ASSERT_EQ(round(scada::monotonic_ns()).retain_written.size(), 1U);
    drop_host();
    start_host(changed_set());
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 3);
    // The record of plant.mode (slot 1 in name order) is left mid-write.
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder->resolve("plant.mode", handle), SCADA_OK);
    auto& record = shared_at<TagRecord>(
        feeder->owners()[0].tags.memory.bytes(),
        sizeof(RegionHeader) +
            ((handle & MAX_TAGS_PER_OWNER) * sizeof(TagRecord)));
    store_shared(record.seq,
                 load_shared(record.seq, std::memory_order_relaxed) + 1,
                 std::memory_order_release);
    feeder.reset();
    const CheckReport report = two_rounds(scada::monotonic_ns());
    ASSERT_EQ(report.retired.size(), 1U);
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(value_in(file, "plant.mode"), 2U);
}

TEST_F(Keeper, NothingIsWrittenFromAnOlderGenerationOnceTheNewRegionExists) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    drop_host();
    start_host(changed_set());
    const std::int64_t now = scada::monotonic_ns();
    feeder.reset();
    // io attaches to generation 2 before scada-tagd looked: its wait runs
    // out, and it writes a newer value there.
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->status().final_waits_expired, 1U);
    write(*again, "plant.mode", SCADA_TYPE_INT64, VALUE_9);
    const CheckReport report = two_rounds(now);
    ASSERT_EQ(report.retired.size(), 1U);
    const RetainFile file = file_of("io");
    EXPECT_FALSE(file.final);
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_9);
}

TEST_F(Keeper, AMovedTagWaitsForTheFinalFileOfItsFormerOwner) {
    TagSet before = retained_set();
    before.owners.push_back({.name = "web",
                             .process = "web",
                             .change_ring_capacity = MIN_CHANGE_RING_CAPACITY});
    TagSet after = before;
    after.tags.at(0).owner = "web";  // plant.level moves from io to web
    start_host(before);
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    drop_host();
    start_host(after);
    // web attaches while io is still in generation 1; io leaves and
    // scada-tagd writes its FINAL file meanwhile.
    Attached web;
    std::jthread attaching([&] { web = attached("web"); });
    const std::int64_t deadline = scada::monotonic_ns() + RETAIN_FINAL_WAIT_NS;
    while (scada::monotonic_ns() < deadline &&
           !std::filesystem::exists(generation_dir(2) / "proc.web")) {
        std::this_thread::yield();
    }
    feeder.reset();
    static_cast<void>(round(scada::monotonic_ns()));
    attaching.join();
    ASSERT_NE(web, nullptr);
    EXPECT_EQ(web->status().final_waits_expired, 0U);
    EXPECT_EQ(read(*web, "plant.level"), VALUE_8);
}

TEST_F(Keeper, FilesOfOwnersThatAreGoneAreRemovedOnceEveryOwnerHasOne) {
    RetainFile gone;
    gone.values = {{"plant.level", TagType::FLOAT64, 1, 0}};
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(
            write_retain_file(directory.get(), "old.owner", gone, detail).ok());
    }
    start_host(retained_set());
    // io has a value (from old.owner) but no file: written at the first
    // check; old.owner is removed at the one after.
    const std::int64_t now = scada::monotonic_ns();
    CheckReport report = round(now);
    EXPECT_EQ(report.retain_written.size(), 1U);
    report = round(now + 1);
    EXPECT_EQ(report.retain_files_removed,
              std::vector<std::string>{"old.owner.bin"});
    // The alive file of decision D-171 is written at the first check and is
    // no retain file of an owner.
    EXPECT_EQ(scada::tag::testing::names_in(retain()),
              (std::vector<std::string>{".alive", "io.bin"}));
    EXPECT_EQ(value_in(file_of("io"), "plant.level"), 1U);
}

TEST_F(Keeper, TwoGenerationChangesInARowKeepTheLastValue) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 1);
    drop_host();
    start_host(changed_set());  // generation 2
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    drop_host();
    TagSet third = changed_set();
    third.tags.push_back(
        {.name = "plant.third", .owner = "io", .type = TagType::BOOL});
    start_host(third);  // generation 3; 1 and 2 are retired, io is in 1
    ASSERT_EQ(host().generation(), 3U);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 3);
    feeder.reset();
    const CheckReport report = two_rounds(scada::monotonic_ns());
    EXPECT_EQ(report.retired.size(), 2U);
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->status().final_waits_expired, 0U);
    EXPECT_EQ(read(*again, "plant.mode"), 3U);
}

// Decision D-228: a change while scada-tagd runs hands the retain keeper to
// the new generation. What the owner writes in the old generation until it
// leaves is written FINAL there, and its attach to the new generation takes
// it without waiting out the FINAL wait.
TEST_F(Keeper, AChangeWhileRunningKeepsWhatTheOwnerWroteUntilItLeft) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 1);
    std::string change_detail;
    ASSERT_TRUE(host().change(changed_set(), change_detail).ok())
        << change_detail;
    ASSERT_EQ(host().generation(), 2U);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);  // still in gen 1
    feeder.reset();
    const CheckReport report = two_rounds(scada::monotonic_ns());
    EXPECT_EQ(report.retired.size(), 1U);
    const Attached again = attached("io");
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->status().final_waits_expired, 0U);
    EXPECT_EQ(read(*again, "plant.mode"), 2U);
}

// Decision D-279, D1 (a defect found and fixed): an owner of the current
// and of a retired generation has its file loaded once for each, and its
// names count once. Its file holds what it wrote, so nothing is rewritten.
TEST_F(Keeper, AnOwnerInTwoGenerationsIsNotRewrittenForNothing) {
    start_host(retained_set());
    const Attached feeder = attached("io");  // stays in generation 1
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    std::string detail;
    ASSERT_TRUE(host().change(changed_set(), detail).ok()) << detail;
    EXPECT_TRUE(round(now + INTERVAL_NS).retain_written.empty());
    EXPECT_TRUE(round(now + (2 * INTERVAL_NS)).retain_written.empty());
}

// Decision D-279, D2 (a defect found and fixed): a value read from the
// region of a retired generation is not a write of the owner in this life
// of the keeper. A later rewrite that still carries it keeps the time the
// generation retired as its stamp, never the time of the read or of the
// rewrite (section 12: a rewrite never makes a value look newer than it
// is; the C++ review of PR 373 for the read).
TEST_F(Keeper, AValueReadFromARetiredGenerationKeepsTheTimeItRetired) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 1);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    std::string detail;
    ASSERT_TRUE(host().change(changed_set(), detail).ok()) << detail;
    // The generation retired before this; its region is read later.
    const RetainClockSample retired = retain_clock_now();
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);  // in gen 1
    feeder.reset();
    ASSERT_EQ(two_rounds(now + 1).retired.size(), 1U);  // io's FINAL file
    // Generation 2: io writes plant.mode only. plant.level is still the
    // value read from generation 1.
    feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(read(*feeder, "plant.level"), VALUE_8);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 2);
    // A retain_now change: written within the gate of decision D-62.
    ASSERT_EQ(writes_within_the_gate(now + 1), 1U);
    const RetainFile file = file_of("io");
    EXPECT_EQ(value_in(file, "plant.level"), VALUE_8);
    EXPECT_EQ(value_in(file, "plant.mode"), 2U);
    EXPECT_EQ(file.boot_id, retired.boot_id);
    EXPECT_LE(file.written_boottime_ns, retired.boottime_ns);
}

// Decision D-228: after a change, a retain file written for the new
// generation carries the new tag set's config hash, not the one the keeper
// was started with.
TEST_F(Keeper, AFileWrittenAfterAChangeCarriesTheNewConfigHash) {
    start_host(retained_set());
    std::string change_detail;
    ASSERT_TRUE(host().change(changed_set(), change_detail).ok())
        << change_detail;
    static_cast<void>(two_rounds(scada::monotonic_ns()));
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 3);
    static_cast<void>(two_rounds(scada::monotonic_ns()));
    std::string why;
    const Result<ConfigHash> expected = config_hash(changed_set(), why);
    ASSERT_TRUE(expected.ok()) << why;
    const RetainFile file = file_of("io");
    EXPECT_EQ(file.config_hash, expected.value());
    EXPECT_EQ(value_in(file, "plant.mode"), std::optional<std::uint64_t>(3));
}

// Issue #65 (decision D-54): records left in a queue of a retired
// generation are counted when scada-tagd removes it.
TEST_F(Keeper, RecordsLeftInARemovedGenerationAreCountedPerQueue) {
    start_host(retained_set());
    // The consumer first: the producer looks for its region at attach.
    Attached reader = attached("web");
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_NE(reader, nullptr);
    constexpr std::uint64_t POSTED = 3;
    ASSERT_TRUE(posts_events(*feeder, POSTED));
    drop_host();
    start_host(changed_set());
    feeder.reset();
    reader.reset();
    const CheckReport report = two_rounds(scada::monotonic_ns());
    ASSERT_EQ(report.retired.size(), 1U);
    const RetiredGeneration& retired = report.retired.at(0);
    ASSERT_TRUE(retired.removed);
    ASSERT_EQ(retired.unconsumed.size(), 1U);
    const UnconsumedQueue& left = retired.unconsumed.at(0);
    EXPECT_EQ(left.queue, "events.io");
    EXPECT_TRUE(left.events);
    EXPECT_TRUE(left.known);
    EXPECT_EQ(left.first, 0U);
    EXPECT_EQ(left.end, POSTED);
    EXPECT_EQ(left.records, POSTED);
}

// Review of PR #82 (T5): a retired generation whose header cannot be read
// is reported with one entry, its queues and their records unknown.
TEST_F(Keeper, AGenerationWithoutAReadableHeaderIsReportedUnknown) {
    start_host(retained_set());
    drop_host();
    std::filesystem::remove(generation_dir(1) / "header");
    start_host(changed_set());
    const CheckReport report = two_rounds(scada::monotonic_ns());
    ASSERT_EQ(report.retired.size(), 1U);
    const RetiredGeneration& retired = report.retired.at(0);
    ASSERT_TRUE(retired.removed);
    ASSERT_EQ(retired.unconsumed.size(), 1U);
    const UnconsumedQueue& left = retired.unconsumed.at(0);
    EXPECT_TRUE(left.queue.empty());
    EXPECT_TRUE(left.events);
    EXPECT_FALSE(left.known);
}

// Issue #65 (decision D-54): nothing of a queue is carried into the next
// generation. Through two changes in a row, a consumer that attaches first
// creates its region with the producer's `write_seq` 0, and event ids start
// at 0 again.
TEST_F(Keeper, EventIdsStartAtZeroAfterEachOfTwoGenerationChanges) {
    const std::vector<TagSet> sets = {retained_set(), changed_set(),
                                      retained_set()};
    for (std::size_t round = 0; round < sets.size(); ++round) {
        if (round > 0) {
            drop_host();
        }
        start_host(sets.at(round));
        ASSERT_EQ(host().generation(), round + 1);
        EXPECT_TRUE(first_event_has_id_zero()) << "round " << round;
    }
}

}  // namespace

// Decision D-59: format version 2 keeps quality and flags.
namespace {

constexpr std::int64_t FIXED_SOURCE_TIME = 1'000;

// Writes `value` to `name` with `quality` and `flags` and a fixed source
// time, so that only quality and flags differ between two writes.
void write_flagged(Attachment& feeder, std::string_view name,
                   std::uint64_t value, std::uint8_t quality,
                   std::uint16_t flags) {
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder.resolve(name, handle), SCADA_OK);
    scada_value written{};
    written.type = SCADA_TYPE_INT64;
    written.quality = quality;
    written.quality_flags = flags;
    written.value = value;
    written.source_time_ns = FIXED_SOURCE_TIME;
    ASSERT_EQ(feeder.write(handle, written), SCADA_OK);
}

TEST_F(Keeper, AChangeOfQualityOrFlagsAloneIsWritten) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write_flagged(*feeder, "plant.mode", 2, SCADA_QUALITY_GOOD, 0);
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    RetainFile file = file_of("io");
    EXPECT_EQ(file.version, RETAIN_FORMAT_VERSION);
    ASSERT_NE(find_retained(file, "plant.mode"), nullptr);
    EXPECT_EQ(find_retained(file, "plant.mode")->quality, Quality::GOOD);
    EXPECT_EQ(find_retained(file, "plant.mode")->quality_flags, 0U);
    // The stamp of this boot (decision D-59, point 2).
    const RetainClockSample clock = retain_clock_now();
    EXPECT_EQ(file.boot_id, clock.boot_id);
    EXPECT_GT(file.written_boottime_ns, 0);
    EXPECT_LE(file.written_boottime_ns, clock.boottime_ns);

    // SUBSTITUTED alone: plant.mode is RETAIN_NOW, so as soon as the gate
    // of D-62 lets it.
    write_flagged(*feeder, "plant.mode", 2, SCADA_QUALITY_GOOD,
                  SCADA_FLAG_SUBSTITUTED);
    ASSERT_EQ(round_after_the_gate(now).retain_written.size(), 1U);
    file = file_of("io");
    EXPECT_EQ(find_retained(file, "plant.mode")->quality_flags,
              SCADA_FLAG_SUBSTITUTED);
    // The quality alone.
    write_flagged(*feeder, "plant.mode", 2, SCADA_QUALITY_UNCERTAIN,
                  SCADA_FLAG_SUBSTITUTED);
    ASSERT_EQ(round_after_the_gate(now + GATE_NS).retain_written.size(), 1U);
    EXPECT_EQ(find_retained(file_of("io"), "plant.mode")->quality,
              Quality::UNCERTAIN);
    // No change: no write.
    EXPECT_TRUE(round(now + (3 * GATE_NS)).retain_written.empty());
}

TEST_F(Keeper, ARestoredValueNotWrittenSinceKeepsTheQualityOnFile) {
    RetainFile stored;
    stored.values = {{"plant.mode", TagType::INT64, VALUE_7, FIXED_SOURCE_TIME,
                      Quality::GOOD, to_raw(QualityFlag::SUBSTITUTED)}};
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", stored, detail).ok())
            << detail;
    }
    start_host(retained_set());
    const std::int64_t now = migrated();
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(feeder->status().values_restored, 1U);
    // The restored record (UNCERTAIN, RESTORED, SUBSTITUTED) is no change.
    EXPECT_TRUE(round(now + INTERVAL_NS).retain_written.empty());
    // A write of another tag writes the file again; plant.mode keeps what
    // the owner stored, not what the restore made of it.
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    ASSERT_EQ(round(now + (2 * INTERVAL_NS)).retain_written.size(), 1U);
    const RetainFile file = file_of("io");
    ASSERT_NE(find_retained(file, "plant.mode"), nullptr);
    EXPECT_EQ(*find_retained(file, "plant.mode"), stored.values.at(0));
    EXPECT_EQ(value_in(file, "plant.level"), VALUE_5);
}

// Contract 1.1, section 12 (#89): the record of a restore under an age
// bound, BAD with RESTORED, is no change, and the file keeps the value.
// `stored` is written without a stamp, so its age is unknown and any bound
// applies.
class KeeperWithBound : public Keeper {
protected:
    void SetUp() override {
        Keeper::SetUp();
        stored_.values = {{"plant.mode", TagType::INT64, VALUE_7,
                           FIXED_SOURCE_TIME, Quality::GOOD,
                           to_raw(QualityFlag::SUBSTITUTED)}};
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", stored_, detail).ok())
            << detail;
        start_host(retained_set());
        // Checks after these write only what the restore changed.
        start_ = migrated() + INTERVAL_NS;
    }

    // A retain interval after the first checks (`migrated`).
    [[nodiscard]] std::int64_t start() const { return start_; }

    // The process `io`, attached with a bound on plant.mode.
    [[nodiscard]] Attached bounded() const {
        AttachOptions with_bound = options();
        with_bound.retain_bounds = {{"plant.mode", 1}};
        std::string detail;
        Result<Attached> result = Attachment::attach("io", with_bound, detail);
        EXPECT_TRUE(result.ok()) << result.status().message() << ": " << detail;
        return result.ok() ? std::move(result).value() : nullptr;
    }

    [[nodiscard]] const RetainedValue& stored() const {
        return stored_.values.at(0);
    }

    // The owner writes plant.mode BAD after the restore, with `value` and
    // `flags` (decision D-45): the value leaves the file at its next write.
    void expect_bad_write_removes(Attachment& feeder, std::uint64_t value,
                                  std::uint16_t flags) {
        const std::int64_t now = start();
        EXPECT_TRUE(round(now).retain_written.empty());
        write_flagged(feeder, "plant.mode", value, SCADA_QUALITY_BAD, flags);
        write(feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
        ASSERT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
        const RetainFile file = file_of("io");
        EXPECT_EQ(find_retained(file, "plant.mode"), nullptr);
        EXPECT_EQ(value_in(file, "plant.level"), VALUE_5);
    }

private:
    RetainFile stored_;
    std::int64_t start_ = 0;
};

TEST_F(KeeperWithBound, ARestoreBeyondTheBoundIsNoChangeAndKeepsTheValue) {
    const Attached feeder = bounded();
    ASSERT_NE(feeder, nullptr);
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder->resolve("plant.mode", handle), SCADA_OK);
    scada_value restored{};
    ASSERT_EQ(feeder->read(handle, restored), SCADA_OK);
    ASSERT_EQ(restored.quality, SCADA_QUALITY_BAD);
    ASSERT_EQ(restored.quality_flags,
              SCADA_FLAG_RESTORED | SCADA_FLAG_SUBSTITUTED);
    const std::int64_t now = start();
    EXPECT_TRUE(round(now).retain_written.empty());
    // A write of another tag writes the file again; plant.mode stays as the
    // owner stored it, for a later restore to judge again.
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    ASSERT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
    const RetainFile file = file_of("io");
    ASSERT_NE(find_retained(file, "plant.mode"), nullptr);
    EXPECT_EQ(*find_retained(file, "plant.mode"), stored());
}

TEST_F(KeeperWithBound, AWriteOfTheOwnerAsBadStillRemovesTheValue) {
    const Attached feeder = bounded();
    ASSERT_NE(feeder, nullptr);
    expect_bad_write_removes(*feeder, VALUE_7, 0);
}

TEST_F(KeeperWithBound, ABadWriteWithRestoredButOtherFlagsRemovesTheValue) {
    const Attached feeder = bounded();
    ASSERT_NE(feeder, nullptr);
    // The value and source time on file, but not the carried SUBSTITUTED:
    // not what the restore wrote, so the owner's write.
    expect_bad_write_removes(*feeder, VALUE_7, SCADA_FLAG_RESTORED);
}

// T5 of the review of PR 152: a look that cannot read every file says
// nothing; the file keeps the value and the record is looked up again.
TEST_F(KeeperWithBound, AfterAnIncompleteLookTheFileKeepsTheValue) {
    const Attached feeder = bounded();
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = start();
    EXPECT_TRUE(round(now).retain_written.empty());
    // The owner's own file damaged: the look is incomplete. (The keeper
    // still holds the file's values and writes them below.)
    {
        std::ofstream damaged(retain() / "io.bin",
                              std::ios::binary | std::ios::trunc);
        damaged << "not a retain file";
    }
    write_flagged(*feeder, "plant.mode", VALUE_8, SCADA_QUALITY_BAD,
                  SCADA_FLAG_RESTORED | SCADA_FLAG_SUBSTITUTED);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
    ASSERT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
    ASSERT_NE(find_retained(file_of("io"), "plant.mode"), nullptr);
    EXPECT_EQ(*find_retained(file_of("io"), "plant.mode"), stored());
    // The file just written is whole again: the look is complete, and the
    // value no file holds leaves the file.
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    ASSERT_EQ(round_after_the_gate(now + INTERVAL_NS).retain_written.size(),
              1U);
    EXPECT_EQ(find_retained(file_of("io"), "plant.mode"), nullptr);
}

TEST_F(KeeperWithBound, ABadRestoredRecordThatNoFileHoldsLeavesTheFile) {
    const Attached feeder = bounded();
    ASSERT_NE(feeder, nullptr);
    // As a restore from another file would write it, with a value no file
    // holds.
    expect_bad_write_removes(*feeder, VALUE_8,
                             SCADA_FLAG_RESTORED | SCADA_FLAG_SUBSTITUTED);
}

}  // namespace

namespace {

// Decision D-59, point 6: generation 1 has a hung owner that still holds
// its lock, generation 2 holds that owner's newer value, and generation 3
// has no region of it yet. At the 30-s timeout of generation 1 nothing of
// it may replace the value of generation 2, which is on file marked FINAL.
TEST_F(Keeper,
       AtTheTimeoutAHungOwnerNeverOverwritesTheValueOfANewerGeneration) {
    start_host(retained_set());  // generation 1
    const Attached hung = attached("io");
    ASSERT_NE(hung, nullptr);
    write(*hung, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    drop_host();
    start_host(changed_set());  // generation 2
    {
        // Its wait for the FINAL file of generation 1 runs out: the owner
        // there never leaves.
        const Attached newer = attached("io");
        ASSERT_NE(newer, nullptr);
        write(*newer, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    }
    drop_host();
    TagSet third = changed_set();
    third.tags.push_back(
        {.name = "plant.third", .owner = "io", .type = TagType::BOOL});
    // Generation 3; 1 and 2 are retired. io has left generation 2: the
    // first checks write its FINAL file with VALUE_6 and remove it.
    start_host(third);
    ASSERT_EQ(host().generation(), 3U);
    const std::int64_t now = scada::monotonic_ns();
    CheckReport report = two_rounds(now);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_EQ(report.retired[0].generation, 2U);
    RetainFile file = file_of("io");
    ASSERT_TRUE(file.final);
    ASSERT_EQ(file.source.generation, 2U);
    ASSERT_EQ(value_in(file, "plant.mode"), VALUE_6);

    // Generation 1 times out with io still attached.
    report = two_rounds(now + RETIRED_TIMEOUT_NS);
    ASSERT_EQ(report.retired.size(), 1U);
    EXPECT_EQ(report.retired[0].generation, 1U);
    EXPECT_TRUE(report.retired[0].timed_out);
    file = file_of("io");
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_6);
    EXPECT_TRUE(file.final);
    EXPECT_EQ(file.source.generation, 2U);
}

}  // namespace

// Decision D-59, point 4: a tag that moved to another owner keeps its value
// when the new owner attaches late.
namespace {

// The tag set of `Keeper::retained_set` with every tag moved from `io` to
// `web`, and `io` no longer an owner.
TagSet moved_to_web(TagSet set) {
    set.owners = {{.name = "web",
                   .process = "web",
                   .change_ring_capacity = MIN_CHANGE_RING_CAPACITY}};
    for (auto& tag : set.tags) {
        tag.owner = "web";
    }
    return set;
}

class MovedKeeper : public Keeper {
protected:
    // Generation 1 with `former`, attached as io, having written `value`
    // to plant.level; then generation 2 with the tags moved to web.
    [[nodiscard]] Attached former_wrote(std::uint64_t value) {
        start_host(retained_set());
        Attached former = attached("io");
        if (former != nullptr) {
            write(*former, "plant.level", SCADA_TYPE_FLOAT64, value);
        }
        drop_host();
        start_host(moved_to_web(retained_set()));
        return former;
    }

    // What the restore of `process` did for plant.level.
    [[nodiscard]] static scada_tag_retain_info_t level_info(
        Attachment& process) {
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        scada_tag_retain_info_t info{};
        EXPECT_EQ(process.resolve("plant.level", handle), SCADA_OK);
        EXPECT_EQ(process.retain_info(handle, info), SCADA_OK);
        return info;
    }

    // True if web.bin or io.bin holds `value` for plant.level.
    [[nodiscard]] bool value_somewhere(std::uint64_t value) const {
        const bool web_has =
            has_file("web") && value_in(file_of("web"), "plant.level") == value;
        const bool io_has =
            has_file("io") && value_in(file_of("io"), "plant.level") == value;
        return web_has || io_has;
    }

    // Changes to `target` under a limit on descriptors raised one at a time
    // from the lowest free one, until the change succeeds; a change that
    // fails before the switch leaves nothing (D-262). Fails unless the
    // change that succeeded could not watch its generation.
    [[nodiscard]] ::testing::AssertionResult changes_with_its_watch_failed(
        const TagSet& target) {
        rlimit saved{};
        const int lowest_free = ::dup(0);
        if (::getrlimit(RLIMIT_NOFILE, &saved) != 0 || lowest_free < 0 ||
            ::close(lowest_free) != 0) {
            return ::testing::AssertionFailure() << "no descriptor limit";
        }
        constexpr rlim_t MOST_EXTRA = 64;
        bool changed = false;
        for (rlim_t extra = 0; extra < MOST_EXTRA && !changed; ++extra) {
            rlimit tight = saved;
            tight.rlim_cur = static_cast<rlim_t>(lowest_free) + extra;
            const bool limited = ::setrlimit(RLIMIT_NOFILE, &tight) == 0;
            std::string detail;
            changed = limited && host().change(target, detail).ok();
            if (::setrlimit(RLIMIT_NOFILE, &saved) != 0 || !limited) {
                return ::testing::AssertionFailure() << "setrlimit";
            }
        }
        const bool unwatched =
            std::ranges::any_of(host().notes(), [](const std::string& note) {
                return note.find("are not watched") != std::string::npos;
            });
        if (!changed || !unwatched) {
            return ::testing::AssertionFailure()
                   << "the change never failed only at its watch";
        }
        return ::testing::AssertionSuccess();
    }

    // Generation 1 with io attached: it writes VALUE_7, which a check writes
    // to io.bin, then `value`, and leaves.
    [[nodiscard]] ::testing::AssertionResult io_wrote_and_left(
        std::uint64_t value) {
        start_host(retained_set());
        Attached former = attached("io");
        if (former == nullptr) {
            return ::testing::AssertionFailure() << "io did not attach";
        }
        write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
        if (round(scada::monotonic_ns()).retain_written.size() != 1U) {
            return ::testing::AssertionFailure() << "io.bin was not written";
        }
        write(*former, "plant.level", SCADA_TYPE_FLOAT64, value);
        return ::testing::AssertionSuccess();  // io leaves here
    }

    // web.bin holds `value` for plant.level, taken from another owner's
    // FINAL file (D-269).
    [[nodiscard]] ::testing::AssertionResult web_holds_adopted(
        std::uint64_t value) const {
        if (!has_file("web")) {
            return ::testing::AssertionFailure() << "no web.bin";
        }
        const RetainFile file = file_of("web");
        const RetainedValue* level = find_retained(file, "plant.level");
        if (level == nullptr || level->value != value || !level->adopted ||
            level->source_not_final) {
            return ::testing::AssertionFailure()
                   << "web.bin does not hold " << value
                   << " adopted from a FINAL file";
        }
        return ::testing::AssertionSuccess();
    }

    // Rounds at `now + first` and the `count - 1` ns after it; fails at the
    // first after which no file holds `value`.
    [[nodiscard]] ::testing::AssertionResult rounds_keep(std::int64_t now,
                                                         int first, int count,
                                                         std::uint64_t value) {
        for (int i = first; i < first + count; ++i) {
            static_cast<void>(round(now + i));
            if (!value_somewhere(value)) {
                return ::testing::AssertionFailure() << "after round " << i;
            }
        }
        return ::testing::AssertionSuccess();
    }
};

constexpr int ROUNDS = 6;

// (a) The old generation is removed and its FINAL file is used: no wait.
TEST_F(MovedKeeper, ATagAttachedAfterTheOldGenerationWasRemovedTakesItsFinal) {
    Attached former = former_wrote(VALUE_7);
    ASSERT_NE(former, nullptr);
    former.reset();  // io leaves generation 1
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(two_rounds(now).retired.size(), 1U);
    ASSERT_FALSE(std::filesystem::exists(generation_dir(1)));
    // io is in no generation any more. Its value of the moved tag goes to
    // the file of web, which has not attached, before io.bin is removed.
    ASSERT_TRUE(rounds_keep(now, 2, ROUNDS, VALUE_7));
    EXPECT_FALSE(has_file("io"));
    EXPECT_EQ(value_in(file_of("web"), "plant.level"), VALUE_7);

    const std::int64_t start = scada::monotonic_ns();
    const Attached web = attached("web");
    ASSERT_NE(web, nullptr);
    EXPECT_LT(scada::monotonic_ns() - start, RETAIN_FINAL_WAIT_NS / 2);
    EXPECT_EQ(web->status().final_waits_expired, 0U);
    EXPECT_EQ(read(*web, "plant.level"), VALUE_7);
    // Review B3: from web's own file, but taken from io's: that origin,
    // and io's file was FINAL.
    const scada_tag_retain_info_t info = level_info(*web);
    EXPECT_EQ(info.origin, SCADA_RETAIN_OTHER_OWNER);
    EXPECT_EQ(info.final_wait_expired, 0);
    const RetainFile level_file = file_of("web");
    const RetainedValue* level = find_retained(level_file, "plant.level");
    ASSERT_NE(level, nullptr);
    EXPECT_TRUE(level->adopted);
    EXPECT_FALSE(level->source_not_final);
}

// (b) The wait runs out while the former owner is still in the old
// generation: the periodic file is used, and the expired wait counted.
TEST_F(MovedKeeper, ATagWhoseFormerOwnerStaysTakesThePeriodicFileAfterTheWait) {
    start_host(retained_set());
    const Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    // The first write of an owner is at once: the periodic file.
    ASSERT_EQ(round(scada::monotonic_ns()).retain_written.size(), 1U);
    // A later value that only a FINAL file would hold.
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    drop_host();
    start_host(moved_to_web(retained_set()));

    const Attached web = attached("web");  // io holds on: the wait runs out
    ASSERT_NE(web, nullptr);
    EXPECT_EQ(web->status().final_waits_expired, 1U);
    EXPECT_EQ(read(*web, "plant.level"), VALUE_7);
    const scada_tag_retain_info_t info = level_info(*web);
    EXPECT_EQ(info.origin, SCADA_RETAIN_OTHER_OWNER);
    EXPECT_EQ(info.final_wait_expired, 1);
}

// (c) The file of the new owner is on disk before the file of the former
// owner, which is in no generation any more, is unlinked: at no point is
// the value on file nowhere.
TEST_F(MovedKeeper, TheNewOwnersFileIsWrittenBeforeTheFormerOwnersIsRemoved) {
    Attached former = former_wrote(VALUE_7);
    ASSERT_NE(former, nullptr);
    former.reset();
    // The FINAL file of io; then web attaches, before the removal of
    // generation 1, and restores from it.
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now));
    ASSERT_TRUE(file_of("io").final);
    const Attached web = attached("web");
    ASSERT_NE(web, nullptr);
    ASSERT_EQ(read(*web, "plant.level"), VALUE_7);
    ASSERT_TRUE(rounds_keep(now, 1, ROUNDS, VALUE_7));
    EXPECT_FALSE(has_file("io"));
    // Restored by web from io's FINAL file and not written since: web's
    // file marks it as taken from another owner (review B3).
    const RetainFile level_file = file_of("web");
    const RetainedValue* level = find_retained(level_file, "plant.level");
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->value, VALUE_7);
    EXPECT_TRUE(level->adopted);
    EXPECT_FALSE(level->source_not_final);
}

// The tag set of `Keeper::retained_set` with plant.level moved to `web`;
// `io` keeps plant.mode and plant.count.
TagSet level_to_web(TagSet set) {
    set.owners.push_back({.name = "web",
                          .process = "web",
                          .change_ring_capacity = MIN_CHANGE_RING_CAPACITY});
    for (auto& tag : set.tags) {
        if (tag.name == "plant.level") {
            tag.owner = "web";
        }
    }
    return set;
}

class LostTags : public MovedKeeper {
protected:
    // `count` rounds a retain interval apart, from `now` on.
    void rounds(std::int64_t& now, int count) {
        for (int i = 0; i < count; ++i) {
            now += INTERVAL_NS;
            static_cast<void>(round(now));
        }
    }
    // Moves plant.level from io to web and has web, attached at once, read
    // io's copy and write VALUE_9, which reaches web's file. `web` stays
    // attached, so that no FINAL file of web is written.
    void web_writes_after_the_move(std::int64_t now, Attached& web) {
        std::string detail;
        ASSERT_TRUE(host().change(level_to_web(retained_set()), detail).ok())
            << detail;
        // web attaches while io is still in generation 1: no wait for its FINAL
        // file.
        AttachOptions quick = options();
        quick.retain_final_wait_ns = 1;
        Result<Attached> attached = Attachment::attach("web", quick, detail);
        ASSERT_TRUE(attached.ok()) << detail;
        web = std::move(attached.value());
        ASSERT_EQ(read(*web, "plant.level"), VALUE_7);
        write(*web, "plant.level", SCADA_TYPE_FLOAT64, VALUE_9);
        ASSERT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
        ASSERT_EQ(value_in(file_of("web"), "plant.level"), VALUE_9);
    }

    // What a restore of web's plant.level gives now.
    void expect_web_restores(std::uint64_t expected) {
        const Fd directory = scada::tag::testing::open_directory(retain());
        const std::vector<WantedValue> wanted = {
            {"plant.level", TagType::FLOAT64}};
        const LoadedValues loaded =
            load_retained(directory.get(), uid(), "web", wanted);
        const std::optional<RetainedValue>& restored = loaded.values.at(0);
        ASSERT_TRUE(restored.has_value());
        if (restored.has_value()) {
            EXPECT_EQ(restored->value, expected);
        }
        EXPECT_TRUE(loaded.sources.at(0).own);
    }
};

constexpr int SETTLE_ROUNDS = 6;

// Decision D-279, the purge: once the tag's new owner has its file, the
// former owner's next file holds no record of the tag it lost.
TEST_F(LostTags, AFileWrittenAfterAMoveHoldsNoRecordOfALostTag) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, 1);
    std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    std::string detail;
    ASSERT_TRUE(host().change(level_to_web(retained_set()), detail).ok())
        << detail;
    feeder.reset();  // io leaves generation 1; neither attaches to 2
    rounds(now, SETTLE_ROUNDS);
    EXPECT_EQ(value_in(file_of("web"), "plant.level"), VALUE_7);
    const RetainFile former = file_of("io");
    EXPECT_EQ(find_retained(former, "plant.level"), nullptr);
    EXPECT_EQ(value_in(former, "plant.mode"), 1U);
}

// Decision D-279, D2 (the C++ review of PR 373): a value the keeper reads
// from a retired region is stamped with the time its generation retired,
// not the time of the read. The new owner wrote the tag after the move
// and before the keeper read the former owner's region; the former owner's
// FINAL file must not then look later than the new owner's file.
TEST_F(LostTags, ANewOwnersWriteBeforeTheOldRegionIsReadStillWins) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    Attached web;
    web_writes_after_the_move(now, web);
    ASSERT_FALSE(HasFatalFailure());
    // io leaves now: the keeper reads its region after web's write, and
    // writes its FINAL file, which still holds its copy (it owned the tag
    // in generation 1).
    former.reset();
    static_cast<void>(round(now + (2 * INTERVAL_NS)));
    const RetainFile io_file = file_of("io");
    ASSERT_TRUE(io_file.final);
    ASSERT_EQ(value_in(io_file, "plant.level"), VALUE_7);
    // A restore now, before the purge, takes web's value.
    expect_web_restores(VALUE_9);
}

// Decision D-279, D2 (the C++ review of PR 373), the start path: scada-tagd
// restarts on a tag set that moves plant.level to web and finds io's
// generation retired, the next one being the one it created. web writes
// and its file is written; io then writes in its retired generation, every
// tag it has there (a file is as old as its oldest value), and the keeper
// reads that after web's file: io's values take the time of the start,
// not of the read, and web's value is restored.
TEST_F(LostTags, ANewOwnersWriteAfterARestartBeatsTheRetiredGeneration) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    drop_host();
    start_host(level_to_web(retained_set()));
    AttachOptions quick = options();
    quick.retain_final_wait_ns = 1;  // io's FINAL file is not written yet
    std::string detail;
    Result<Attached> web = Attachment::attach("web", quick, detail);
    ASSERT_TRUE(web.ok()) << detail;
    write(*web.value(), "plant.level", SCADA_TYPE_FLOAT64, VALUE_9);
    const std::int64_t later = scada::monotonic_ns();
    static_cast<void>(round(later));
    ASSERT_EQ(value_in(file_of("web"), "plant.level"), VALUE_9);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    write(*former, "plant.mode", SCADA_TYPE_INT64, 2);
    static_cast<void>(round(later + INTERVAL_NS));
    former.reset();
    static_cast<void>(round(later + (2 * INTERVAL_NS)));
    const RetainFile io_file = file_of("io");
    ASSERT_TRUE(io_file.final);
    ASSERT_EQ(value_in(io_file, "plant.level"), VALUE_8);
    expect_web_restores(VALUE_9);
}

// Decision D-279, case (b): the former owner keeps other tags and writes
// its file again after the move; a move back restores the new owner's
// value, not the former owner's old copy. The purge keeps the copy out of
// the former owner's file (the test above); here the new owner's FINAL
// file, written after that rewrite, would also win by its stamp, so this
// test holds the end-to-end result, not the purge alone.
TEST_F(LostTags, AMoveBackRestoresTheNewOwnersValueNotTheOldCopy) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    write(*former, "plant.mode", SCADA_TYPE_INT64, 1);
    std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    std::string detail;
    const TagSet moved = level_to_web(retained_set());
    ASSERT_TRUE(host().change(moved, detail).ok()) << detail;
    former.reset();
    rounds(now, SETTLE_ROUNDS);  // generation 1 finished and removed
    former = attached("io");
    Attached web = attached("web");
    ASSERT_NE(former, nullptr);
    ASSERT_NE(web, nullptr);
    ASSERT_EQ(read(*web, "plant.level"), VALUE_7);
    write(*web, "plant.level", SCADA_TYPE_FLOAT64, VALUE_9);
    rounds(now, SETTLE_ROUNDS);
    write(*former, "plant.mode", SCADA_TYPE_INT64, 2);  // io.bin written again
    rounds(now, SETTLE_ROUNDS);
    ASSERT_EQ(value_in(file_of("web"), "plant.level"), VALUE_9);
    // The move back, to a set with another hash.
    ASSERT_TRUE(host().change(changed_set(), detail).ok()) << detail;
    former.reset();
    web.reset();
    rounds(now, SETTLE_ROUNDS);
    const Attached back = attached("io");
    ASSERT_NE(back, nullptr);
    EXPECT_EQ(read(*back, "plant.level"), VALUE_9);
    EXPECT_EQ(read(*back, "plant.mode"), 2U);
}

// Decision D-279: two other owners' files hold a moved tag differently and
// neither is provably later (two boots, no synchronised clock). The new
// owner, not attached, takes the most recently written one's value, and
// the check reports it once with both values and both stamps.
// True if `problem` is the AMBIGUOUS_RESTORE of `owner` described by
// `expected`.
::testing::AssertionResult same_ambiguity(const RetainProblem& problem,
                                          std::string_view owner,
                                          const AmbiguousRestore& expected) {
    const AmbiguousRestore& got = problem.ambiguous;
    const auto fields = [](const AmbiguousRestore& one) {
        return std::tie(one.tag, one.kept_value, one.kept_file, one.kept_stamp,
                        one.other_value, one.other_file, one.other_stamp);
    };
    if (problem.subject != owner || fields(got) != fields(expected)) {
        return ::testing::AssertionFailure()
               << problem.subject << " " << got.tag << " kept "
               << got.kept_value << " " << got.kept_file << " "
               << got.kept_stamp << ", other " << got.other_value << " "
               << got.other_file << " " << got.other_stamp;
    }
    return ::testing::AssertionSuccess();
}

TEST_F(MovedKeeper, AnAmbiguousAdoptionIsReportedOnceWithBothValues) {
    constexpr std::int64_t OLDER = 10;
    constexpr std::int64_t NEWER = 20;
    ASSERT_TRUE(level_file("io", 1, OLDER, NEWER, VALUE_7));
    ASSERT_TRUE(level_file("old", 2, NEWER, OLDER, VALUE_8));
    start_host(moved_to_web(retained_set()));
    constexpr int CHECKS = 3;
    const std::vector<RetainProblem> ambiguous = problems_of(
        RetainProblemKind::AMBIGUOUS_RESTORE, scada::monotonic_ns(), CHECKS);
    ASSERT_EQ(ambiguous.size(), 1U);
    // FLOAT64 bit patterns 8 and 7: subnormal numbers, in their shortest
    // text.
    EXPECT_TRUE(same_ambiguity(
        ambiguous.front(), "web",
        {.tag = "plant.level",
         .kept_value = "4e-323",
         .kept_file = "old.bin",
         .kept_stamp = "20/10/02020202020202020202020202020202/0",
         .other_value = "3.5e-323",
         .other_file = "io.bin",
         .other_stamp = "10/20/01010101010101010101010101010101/0"}));
    EXPECT_EQ(value_in(file_of("web"), "plant.level"), VALUE_8);
}

// Conditions of the lead on the fixes of point 4: the values a new owner
// takes from other owners' files keep what the file holds, follow the same
// rule as attach (one function, `load_retained`), and are only its RETAIN
// tags.
TEST_F(MovedKeeper, TakenValuesKeepTheirFileAndFollowTheRuleOfAttach) {
    constexpr std::int64_t OLDER = 10;
    constexpr std::int64_t NEWER = 20;
    constexpr std::int64_t SOURCE = 1'234;
    const RetainedValue newest{"plant.level", TagType::FLOAT64,
                               VALUE_8,       SOURCE,
                               Quality::GOOD, to_raw(QualityFlag::SUBSTITUTED)};
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        // Decision D-279: of two other files, the one provably later wins;
        // in one boot, by the boot time of the write.
        RetainFile older;
        older.written_time_ns = OLDER;
        older.boot_id.fill(1);
        older.written_boottime_ns = OLDER;
        older.values = {
            {"plant.count", TagType::UINT64, VALUE_9, 0},  // not RETAIN
            {"plant.level", TagType::FLOAT64, VALUE_7, 0}};
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", older, detail).ok());
        RetainFile newer;
        newer.written_time_ns = NEWER;
        newer.boot_id = older.boot_id;
        newer.written_boottime_ns = NEWER;
        newer.values = {newest};
        ASSERT_TRUE(
            write_retain_file(directory.get(), "old", newer, detail).ok());
    }
    start_host(moved_to_web(retained_set()));  // no generation retired
    // What attach would take, by the same function.
    const Fd directory = scada::tag::testing::open_directory(retain());
    const std::vector<WantedValue> wanted = {{"plant.level", TagType::FLOAT64}};
    const LoadedValues attach_takes =
        load_retained(directory.get(), uid(), "web", wanted);
    ASSERT_TRUE(attach_takes.values.at(0).has_value());

    static_cast<void>(round(scada::monotonic_ns()));
    ASSERT_TRUE(has_file("web"));
    const RetainFile web = file_of("web");
    // Only plant.level: plant.count is no RETAIN tag, plant.mode is on no
    // file.
    ASSERT_EQ(web.values.size(), 1U);
    // The newest file, with its quality, flags and source time, marked as
    // taken from a file that was not FINAL (review B3).
    RetainedValue expected =
        attach_takes.values.at(0).value_or(RetainedValue{});
    EXPECT_EQ(expected, newest);
    expected.adopted = true;
    expected.source_not_final = true;
    EXPECT_EQ(web.values.at(0), expected);

    // Attach reports that origin, and the FINAL file it lacked; a write of
    // the owner clears the mark.
    const Attached owner = attached("web");
    ASSERT_NE(owner, nullptr);
    const scada_tag_retain_info_t info = level_info(*owner);
    EXPECT_EQ(info.origin, SCADA_RETAIN_OTHER_OWNER);
    EXPECT_EQ(info.final_wait_expired, 1);
    write(*owner, "plant.level", SCADA_TYPE_FLOAT64, VALUE_9);
    // One retain interval later, and GATE_CHECKS checks (decision D-62).
    const std::int64_t later = scada::monotonic_ns() + INTERVAL_NS;
    ASSERT_EQ(round_after_the_gate(later - GATE_NS).retain_written.size(), 1U);
    const RetainFile level_file = file_of("web");
    const RetainedValue* level = find_retained(level_file, "plant.level");
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->value, VALUE_9);
    EXPECT_FALSE(level->adopted);
    EXPECT_FALSE(level->source_not_final);
}

}  // namespace

// Committee review of PR #91: B1, a write of the owner that keeps value,
// source time and RESTORED is a change unless it is exactly the restore;
// B2, a rewrite never makes a value the owner has not written look new.
namespace {

class KeeperAfterRestore : public Keeper {
protected:
    // io.bin with plant.mode = VALUE_7 at FIXED_SOURCE_TIME, UNCERTAIN, no
    // flag, and `more` values, written in this boot half the time since the
    // boot ago (`old_age`): an age the boot clock can tell.
    void old_file(std::vector<RetainedValue> more = {}) {
        RetainFile file;
        file.values = {{"plant.mode", TagType::INT64, VALUE_7,
                        FIXED_SOURCE_TIME, Quality::UNCERTAIN, 0}};
        file.values.insert(file.values.end(), more.begin(), more.end());
        std::ranges::sort(file.values, {}, &RetainedValue::name);
        const RetainClockSample now = retain_clock_now();
        age_ = now.boottime_ns / 2;
        file.written_time_ns = now.realtime_ns - age_;
        file.written_boottime_ns = now.boottime_ns - age_;
        file.boot_id = now.boot_id;
        stamp_ = stamp_of(file);
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(write_retain_file(directory.get(), "io", file, detail).ok())
            << detail;
    }

    [[nodiscard]] const RetainStamp& old_stamp() const { return stamp_; }
    [[nodiscard]] std::int64_t old_age() const { return age_; }

private:
    RetainStamp stamp_;
    std::int64_t age_ = 0;
};

TEST_F(KeeperAfterRestore, AWriteThatKeepsRestoredButSetsGoodIsAChange) {
    old_file();
    start_host(retained_set());
    const std::int64_t now = migrated() + INTERVAL_NS;
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    EXPECT_TRUE(round(now).retain_written.empty());  // exactly the restore
    write_flagged(*feeder, "plant.mode", VALUE_7, SCADA_QUALITY_GOOD,
                  SCADA_FLAG_RESTORED);
    ASSERT_EQ(round(now + 1).retain_written.size(), 1U);
    const RetainFile mode_file = file_of("io");
    const RetainedValue* mode = find_retained(mode_file, "plant.mode");
    ASSERT_NE(mode, nullptr);
    EXPECT_EQ(mode->quality, Quality::GOOD);
    EXPECT_EQ(mode->quality_flags, 0U);
}

TEST_F(KeeperAfterRestore, AWriteThatKeepsRestoredButSetsAFlagIsAChange) {
    old_file();
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write_flagged(*feeder, "plant.mode", VALUE_7, SCADA_QUALITY_UNCERTAIN,
                  SCADA_FLAG_RESTORED | SCADA_FLAG_SUBSTITUTED);
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    const RetainFile mode_file = file_of("io");
    const RetainedValue* mode = find_retained(mode_file, "plant.mode");
    ASSERT_NE(mode, nullptr);
    EXPECT_EQ(mode->quality_flags, SCADA_FLAG_SUBSTITUTED);
}

TEST_F(KeeperAfterRestore, TheRewriteAtStartKeepsTheStampOfTheValues) {
    // A name io no longer has: the file is written again at the first
    // check, without that name.
    old_file({{"plant.gone", TagType::INT64, 1, 0}});
    start_host(retained_set());
    ASSERT_EQ(round(scada::monotonic_ns()).retain_written.size(), 1U);
    const RetainFile file = file_of("io");
    EXPECT_EQ(find_retained(file, "plant.gone"), nullptr);
    EXPECT_EQ(stamp_of(file), old_stamp());
    // Restored, the value has the age of the old file, not of the rewrite.
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(feeder->resolve("plant.mode", handle), SCADA_OK);
    scada_tag_retain_info_t info{};
    ASSERT_EQ(feeder->retain_info(handle, info), SCADA_OK);
    EXPECT_EQ(info.age_known, 1);
    EXPECT_GE(info.age_ns, old_age());
}

// Decision D-279, migration (m2): a file written before the purge may hold
// an old copy of a tag its owner lost, which `load` cannot tell from a
// value. Every file the keeper keeps is written again at its first check,
// once, with the stamp and the values it had.
TEST_F(KeeperAfterRestore, TheFirstCheckWritesEveryFileAgainWithItsStamp) {
    old_file({{"plant.level", TagType::FLOAT64, VALUE_5, 0}});
    const RetainFile before = file_of("io");
    start_host(retained_set());
    const std::int64_t now = scada::monotonic_ns();
    const CheckReport first = round(now);
    ASSERT_EQ(first.retain_written.size(), 1U);
    EXPECT_EQ(first.retain_written.at(0).owner, "io");
    const RetainFile after = file_of("io");
    EXPECT_EQ(stamp_of(after), old_stamp());
    EXPECT_EQ(after.values, before.values);
    // Once: nothing more while nothing changes.
    EXPECT_TRUE(round(now + INTERVAL_NS).retain_written.empty());
    EXPECT_TRUE(round(now + (2 * INTERVAL_NS)).retain_written.empty());
}

TEST_F(KeeperAfterRestore,
       ALaterFileKeepsTheStampUntilTheOwnerWroteEveryValue) {
    old_file({{"plant.level", TagType::FLOAT64, VALUE_5, 0}});
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    ASSERT_EQ(feeder->status().values_restored, 2U);
    const std::int64_t now = scada::monotonic_ns();
    // plant.level written, plant.mode not: the periodic file keeps the old
    // stamp.
    write(*feeder, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    ASSERT_EQ(round(now + INTERVAL_NS).retain_written.size(), 1U);
    EXPECT_EQ(stamp_of(file_of("io")), old_stamp());
    // plant.mode written too: the next file has the stamp of its write.
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_8);
    ASSERT_EQ(round_after_the_gate(now + INTERVAL_NS).retain_written.size(),
              1U);
    const RetainFile file = file_of("io");
    EXPECT_GT(file.written_boottime_ns, old_stamp().written_boottime_ns);
    EXPECT_GT(file.written_time_ns, old_stamp().written_time_ns);
}

}  // namespace

// Committee review of PR #93, B4: STALE and COMM_FAIL describe the live
// link, are not restored, and a link that flaps writes nothing.
namespace {

TEST_F(Keeper, AFlappingLinkWritesNothing) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write_flagged(*feeder, "plant.mode", 2, SCADA_QUALITY_GOOD, 0);
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    // plant.mode is RETAIN_NOW: any change would be written at once.
    constexpr int FLAPS = 4;
    for (int i = 1; i <= FLAPS; ++i) {
        write_flagged(
            *feeder, "plant.mode", 2, SCADA_QUALITY_GOOD,
            (i % 2) != 0 ? SCADA_FLAG_STALE | SCADA_FLAG_COMM_FAIL : 0);
        EXPECT_TRUE(round(now + i).retain_written.empty()) << i;
    }
    const RetainFile mode_file = file_of("io");
    const RetainedValue* mode = find_retained(mode_file, "plant.mode");
    ASSERT_NE(mode, nullptr);
    EXPECT_EQ(mode->quality_flags, 0U);
}

}  // namespace

// Committee review of PR #93, B5: a look at the other owners' files that
// cannot see them all takes nothing for certain, so no file of a gone owner
// is removed, and it is reported once.
namespace {

// io.bin with the moved plant.level, and MAX_OWNERS + 1 files of other
// owners that are gone, in the directory `retain`.
::testing::AssertionResult more_files_than_are_read(
    const std::filesystem::path& retain) {
    const Fd directory = scada::tag::testing::open_directory(retain);
    std::string detail;
    RetainFile moved;
    moved.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
    bool written = write_retain_file(directory.get(), "io", moved, detail).ok();
    RetainFile other;
    other.values = {{"other.tag", TagType::INT64, 1, 0}};
    for (std::uint32_t i = 0; written && i <= MAX_OWNERS; ++i) {
        written = write_retain_file(directory.get(), "gone" + std::to_string(i),
                                    other, detail)
                      .ok();
    }
    return written ? ::testing::AssertionSuccess()
                   : ::testing::AssertionFailure() << detail;
}

TEST_F(MovedKeeper, MoreFilesThanAreReadKeepTheFilesOfGoneOwners) {
    ASSERT_TRUE(more_files_than_are_read(retain()));
    start_host(moved_to_web(retained_set()));
    const std::int64_t now = scada::monotonic_ns();
    std::size_t reported = 0;
    constexpr int CHECKS = 4;
    for (int i = 0; i < CHECKS; ++i) {
        const CheckReport report = round(now + i);
        EXPECT_TRUE(report.retain_files_removed.empty()) << i;
        reported += static_cast<std::size_t>(std::ranges::count(
            report.retain_problems, RetainProblemKind::ADOPTION_INCOMPLETE,
            &RetainProblem::kind));
    }
    EXPECT_EQ(reported, 1U);
    EXPECT_TRUE(has_file("io"));
}

}  // namespace

// Committee review of PR #93, N10: the start reads the current owners' own
// files only; a value of a moved tag waits for the FINAL file of its former
// owner.
namespace {

TEST_F(MovedKeeper, TheStartTakesNoValueFromAFormerOwnersPeriodicFile) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    {
        // io's periodic file, older than what io holds.
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        RetainFile periodic;
        periodic.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", periodic, detail).ok());
    }
    drop_host();
    start_host(moved_to_web(retained_set()));
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now));
    EXPECT_FALSE(has_file("web"));  // not from the periodic file
    former.reset();                 // io leaves: its FINAL file holds 8
    ASSERT_TRUE(rounds_keep(now, 1, ROUNDS, VALUE_8));
    EXPECT_EQ(value_in(file_of("web"), "plant.level"), VALUE_8);
}

}  // namespace

// Review D1 and D2 of #93: a look that could not read a file, or that did
// not reach the newest holder of a value, takes nothing.
namespace {

TEST_F(MovedKeeper, AFileThatCannotBeOpenedKeepsTheFilesOfGoneOwners) {
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        RetainFile moved;
        moved.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", moved, detail).ok());
    }
    // Opened with O_NOFOLLOW, a symbolic link fails with ELOOP: an open
    // error, as EMFILE or EIO would be.
    std::filesystem::create_symlink("io.bin", retain() / "link.bin");
    start_host(moved_to_web(retained_set()));
    const std::int64_t now = scada::monotonic_ns();
    for (int i = 0; i < ROUNDS; ++i) {
        const CheckReport report = round(now + (i * INTERVAL_NS));
        EXPECT_TRUE(report.retain_files_removed.empty()) << i;
    }
    EXPECT_TRUE(has_file("io"));
    EXPECT_FALSE(has_file("web"));  // nothing taken from an incomplete look
}

// The newest file holding plant.level sorts after MAX_OWNERS other files:
// an older value seen before the cut is not taken.
::testing::AssertionResult newest_holder_past_the_cut(
    const std::filesystem::path& retain) {
    const Fd directory = scada::tag::testing::open_directory(retain);
    std::string detail;
    RetainFile older;
    older.written_time_ns = 1;
    older.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
    bool written =
        write_retain_file(directory.get(), "a.older", older, detail).ok();
    RetainFile other;
    other.values = {{"other.tag", TagType::INT64, 1, 0}};
    for (std::uint32_t i = 0; written && i < MAX_OWNERS; ++i) {
        written = write_retain_file(directory.get(), "m" + std::to_string(i),
                                    other, detail)
                      .ok();
    }
    RetainFile newest;
    newest.written_time_ns = 2;
    newest.final = true;
    newest.values = {{"plant.level", TagType::FLOAT64, VALUE_8, 0}};
    written =
        written &&
        write_retain_file(directory.get(), "z.newest", newest, detail).ok();
    return written ? ::testing::AssertionSuccess()
                   : ::testing::AssertionFailure() << detail;
}

TEST_F(MovedKeeper, AnOlderValueBeforeTheCutIsNotTaken) {
    ASSERT_TRUE(newest_holder_past_the_cut(retain()));
    start_host(moved_to_web(retained_set()));
    const std::int64_t now = scada::monotonic_ns();
    for (int i = 0; i < ROUNDS; ++i) {
        static_cast<void>(round(now + (i * INTERVAL_NS)));
    }
    EXPECT_FALSE(has_file("web"));
}

// Decision D-269 (#344): the same as (a), through a change while running
// (D-228) instead of a restart. Generation 1's life had already made the
// look for moved values, so the look after the change must be a new one.
TEST_F(MovedKeeper, AChangeWhileRunningMovesTheValueToTheNewOwnersFile) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);  // io.bin
    std::string detail;
    ASSERT_TRUE(host().change(moved_to_web(retained_set()), detail).ok())
        << detail;
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);  // in gen 1
    former.reset();
    ASSERT_TRUE(rounds_keep(now, 1, ROUNDS, VALUE_8));
    EXPECT_FALSE(std::filesystem::exists(generation_dir(1)));
    ASSERT_TRUE(has_file("web"));
    const RetainFile level_file = file_of("web");
    const RetainedValue* level = find_retained(level_file, "plant.level");
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->value, VALUE_8);
    EXPECT_TRUE(level->adopted);
    EXPECT_FALSE(level->source_not_final);
    EXPECT_FALSE(has_file("io"));
}

// Decision D-269 (the lead's review of PR 359): a change whose watch of the
// new generation fails, a fault of the file system (here no descriptor is
// left for the header), forgets the generation left as the current one and
// watches the new one at the next check: the moved value is taken into the
// new owner's file then, not only after a restart. The limit on
// descriptors is raised one at a time until the change succeeds; a change
// that fails before the switch leaves nothing (D-262).
TEST_F(MovedKeeper,
       AChangeWhoseWatchFailsWatchesTheNewGenerationAtTheNextCheck) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);  // io.bin
    former.reset();
    ASSERT_TRUE(changes_with_its_watch_failed(moved_to_web(retained_set())));
    ASSERT_TRUE(rounds_keep(now, 1, ROUNDS, VALUE_8));
    ASSERT_TRUE(has_file("web"));
    EXPECT_EQ(value_in(file_of("web"), "plant.level"), VALUE_8);
    EXPECT_FALSE(has_file("io"));
}

// Decision D-269, at a start (`finish_now`): a generation in which web
// never attached, removed at the start of a later one, leaves no FINAL file
// of web, which would claim that generation's values and keep the value io
// left from being taken.
TEST_F(MovedKeeper, AStartWritesNoFinalFileForAnOwnerThatNeverAttached) {
    ASSERT_TRUE(io_wrote_and_left(VALUE_8));  // generation 1
    TagSet moved = moved_to_web(retained_set());
    drop_host();
    start_host(moved);  // generation 2; web never attaches to it
    for (const std::string_view extra : {"plant.extra", "plant.extra2"}) {
        moved.tags.push_back({.name = std::string(extra),
                              .owner = "web",
                              .type = TagType::BOOL});
        drop_host();
        // Generations 3 and 4: the start of 4 finishes and removes 2.
        start_host(moved);
    }
    ASSERT_EQ(host().generation(), 4U);
    ASSERT_FALSE(std::filesystem::exists(generation_dir(2)));
    ASSERT_TRUE(rounds_keep(scada::monotonic_ns(), 0, ROUNDS, VALUE_8));
    EXPECT_TRUE(web_holds_adopted(VALUE_8));
    EXPECT_FALSE(has_file("io"));
}

// `retained_set` with plant.level moved to web; io keeps its other tags.
TagSet level_moved_to_web(TagSet set) {
    set.owners.push_back({.name = "web",
                          .process = "web",
                          .change_ring_capacity = MIN_CHANGE_RING_CAPACITY});
    for (auto& tag : set.tags) {
        if (tag.name == "plant.level") {
            tag.owner = "web";
        }
    }
    return set;
}

// `set` with one tag of web more: another config hash.
TagSet with_web_extra(TagSet set) {
    set.tags.push_back(
        {.name = "plant.extra", .owner = "web", .type = TagType::BOOL});
    return set;
}

// The file system as it is, with a wall clock that steps back by
// `step_back` while the boot time runs on, as at a first synchronisation
// with a real-time clock that ran ahead.
class SteppedClock final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }
    RetainClockSample clock_now() noexcept override {
        RetainClockSample clock = system_retain_file_ops().clock_now();
        clock.realtime_ns -= back_ns_.load();
        return clock;
    }

    void step_back(std::int64_t step_ns) noexcept { back_ns_ += step_ns; }

private:
    std::atomic<std::int64_t> back_ns_{0};
};

constexpr std::int64_t AN_HOUR_NS = 3'600'000 * NS_PER_MS;

// Decision D-279, D2 (the systems review of PR 373): after a restart of
// scada-tagd, the generation that followed a retired one was created by the
// run before, at a time only its header's wall-clock time tells. The wall
// clock steps back between that creation and the read; the value io writes
// in its retired generation must not then look later than web's write in
// the newer one: its stamp is unknown, and web's own value is kept. The
// restart brings a changed tag set, so that web's generation is retired
// too and web's file keeps the stamp of web's write.
TEST_F(LostTags, AWallClockStepBackBeforeARestartDoesNotMakeAnOldValueWin) {
    SteppedClock clock;
    const TagSet moved = level_to_web(retained_set());
    start_host(retained_set(), &clock);
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    Attached web;
    web_writes_after_the_move(now, web);
    ASSERT_FALSE(HasFatalFailure());
    web.reset();
    drop_host();
    // scada-tagd is down: io writes in its retired generation, every tag it
    // has there (a file is as old as its oldest value), and the wall clock
    // steps back before scada-tagd starts again on the same tag set.
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    write(*former, "plant.mode", SCADA_TYPE_INT64, 2);
    clock.step_back(AN_HOUR_NS);
    start_host(with_web_extra(moved), &clock);
    former.reset();
    const std::int64_t later = scada::monotonic_ns();
    static_cast<void>(round(later));
    static_cast<void>(round(later + INTERVAL_NS));
    const RetainFile io_file = file_of("io");
    ASSERT_TRUE(io_file.final);
    ASSERT_EQ(value_in(io_file, "plant.level"), VALUE_8);
    expect_web_restores(VALUE_9);
}

// Decision D-269 (the lead's review of PR 359): generation 1 has finished
// its own removal of gone owners' files (there were none) before the
// change; after it, the file of io, now a gone owner, is removed once web's
// file holds the value.
TEST_F(MovedKeeper, AChangeAfterARemovalPassStillRemovesTheNewGoneOwner) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);  // io.bin
    // io's file is done now: this check makes generation 1's pass.
    static_cast<void>(round(now + 1));
    std::string detail;
    ASSERT_TRUE(host().change(moved_to_web(retained_set()), detail).ok())
        << detail;
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    former.reset();
    ASSERT_TRUE(rounds_keep(now, 2, ROUNDS, VALUE_8));
    EXPECT_TRUE(web_holds_adopted(VALUE_8));
    EXPECT_FALSE(has_file("io"));
}

// Decision D-269 (the lead's review of PR 359): web, the new owner,
// attaches after io's FINAL file, restores io's value and writes a newer
// one before a second change while running. Its own value is kept, from
// its FINAL file of generation 2, and io's file is removed.
TEST_F(MovedKeeper, ANewOwnersNewerValueSurvivesASecondChange) {
    start_host(retained_set());
    Attached former = attached("io");
    ASSERT_NE(former, nullptr);
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);  // io.bin
    const TagSet moved = moved_to_web(retained_set());
    std::string detail;
    ASSERT_TRUE(host().change(moved, detail).ok()) << detail;
    write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
    former.reset();
    static_cast<void>(round(now + 1));  // io's FINAL file
    Attached web = attached("web");
    ASSERT_NE(web, nullptr);
    ASSERT_EQ(read(*web, "plant.level"), VALUE_8);
    write(*web, "plant.level", SCADA_TYPE_FLOAT64, VALUE_9);
    ASSERT_TRUE(rounds_keep(now, 2, 2, VALUE_9));
    ASSERT_TRUE(host().change(with_web_extra(moved), detail).ok()) << detail;
    web.reset();  // web leaves generation 2
    ASSERT_TRUE(rounds_keep(now, 4, ROUNDS, VALUE_9));
    const RetainFile file = file_of("web");
    const RetainedValue* level = find_retained(file, "plant.level");
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->value, VALUE_9);
    EXPECT_FALSE(level->adopted);
    EXPECT_TRUE(file.final);
    EXPECT_EQ(file.source.generation, 2U);
    EXPECT_FALSE(has_file("io"));
}

// Decision D-269 (the lead's review of PR 359): an incomplete look for
// moved values is reported once per current generation, so again after a
// change while running.
TEST_F(MovedKeeper, AnIncompleteLookIsReportedAgainAfterAChange) {
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        RetainFile moved;
        moved.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
        ASSERT_TRUE(
            write_retain_file(directory.get(), "io", moved, detail).ok());
    }
    // An open error (ELOOP under O_NOFOLLOW): every look is incomplete.
    std::filesystem::create_symlink("io.bin", retain() / "link.bin");
    const TagSet moved = moved_to_web(retained_set());
    start_host(moved);
    const std::int64_t now = scada::monotonic_ns();
    const auto incomplete = [](const CheckReport& report) {
        return std::ranges::count(report.retain_problems,
                                  RetainProblemKind::ADOPTION_INCOMPLETE,
                                  &RetainProblem::kind);
    };
    std::ptrdiff_t before = 0;
    for (int i = 0; i < ROUNDS; ++i) {
        before += incomplete(round(now + (i * INTERVAL_NS)));
    }
    ASSERT_EQ(before, 1);
    std::string detail;
    ASSERT_TRUE(host().change(with_web_extra(moved), detail).ok()) << detail;
    std::ptrdiff_t after = 0;
    for (int i = ROUNDS; i < 2 * ROUNDS; ++i) {
        after += incomplete(round(now + (i * INTERVAL_NS)));
    }
    EXPECT_EQ(after, 1);
    EXPECT_TRUE(has_file("io"));
}

// When web, the new owner of plant.level, attaches.
enum class WebAttaches : std::uint8_t {
    NEVER,
    AFTER_FINAL,    // after the check that wrote io's FINAL file
    AFTER_REMOVAL,  // after every older generation is removed
};

struct MoveCase {
    bool live;           // a change while running (D-228), else a restart
    bool second_change;  // a second change before the first check
    bool io_stays;       // io keeps its other tags, else it is gone
    bool web_before;     // web owned plant.level before io (#351, D-279)
    WebAttaches web;
};

std::string describe_case(const MoveCase& move) {
    std::string text = move.live ? "live" : "restart";
    text += move.second_change ? ", second change" : "";
    text += move.io_stays ? ", io stays" : ", io gone";
    text += move.web_before ? ", web owned it before" : "";
    switch (move.web) {
        case WebAttaches::NEVER:
            return text + ", web never attaches";
        case WebAttaches::AFTER_FINAL:
            return text + ", web attaches after io's FINAL";
        case WebAttaches::AFTER_REMOVAL:
            return text + ", web attaches after the removal";
    }
    return text;
}

class MoveSweep : public MovedKeeper,
                  public ::testing::WithParamInterface<MoveCase> {
protected:
    static constexpr int SWEEP_ROUNDS = 10;

    // io writes VALUE_7 in its generation, which a check writes to io.bin;
    // the tag set changes as `move` says; io writes VALUE_8 in its
    // generation and leaves. After every round VALUE_8 is in a file; at the
    // end it is in web's. With `web_before`, web owned plant.level in the
    // generation before io's and left VALUE_5 in its file, which is FINAL
    // and earlier than io's (#351, D-279).
    void run(const MoveCase& move) {
        SCOPED_TRACE(describe_case(move));
        const std::int64_t now = scada::monotonic_ns();
        ASSERT_TRUE(io_writes_and_the_tag_moves(move, now));
        ASSERT_TRUE(every_round_keeps_the_value(move.web, now));
        EXPECT_TRUE(web_holds_adopted(VALUE_8));
        EXPECT_EQ(has_file("io"), move.io_stays);
    }

private:
    [[nodiscard]] ::testing::AssertionResult io_writes_and_the_tag_moves(
        const MoveCase& move, std::int64_t now) {
        if (move.web_before) {
            if (const ::testing::AssertionResult left = web_leaves_a_file();
                !left) {
                return left;
            }
            drop_host();
        }
        start_host(retained_set());
        Attached former = attached("io");
        if (former == nullptr) {
            return ::testing::AssertionFailure() << "io did not attach";
        }
        write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_7);
        const CheckReport first = round(now);
        if (!has_file("io")) {
            ::testing::AssertionResult failed = ::testing::AssertionFailure();
            failed << "no io.bin; written " << first.retain_written.size()
                   << ", writer bound " << first.retain_writer_bound_reached
                   << ", problems";
            for (const RetainProblem& problem : first.retain_problems) {
                failed << " [" << static_cast<int>(problem.kind) << " "
                       << problem.subject << ": " << problem.detail << "]";
            }
            return failed;
        }
        const TagSet target = move.io_stays ? level_moved_to_web(retained_set())
                                            : moved_to_web(retained_set());
        if (const ::testing::AssertionResult changed = change_to(move, target);
            !changed) {
            return changed;
        }
        write(*former, "plant.level", SCADA_TYPE_FLOAT64, VALUE_8);
        return ::testing::AssertionSuccess();  // io leaves here
    }

    // The rounds after the change: VALUE_8 is in a file after each; web
    // attaches when `when` says and restores it.
    [[nodiscard]] ::testing::AssertionResult every_round_keeps_the_value(
        WebAttaches when, std::int64_t now) {
        Attached web;
        // A retain interval apart: a value adopted for an owner that wrote
        // its file in this life of the keeper waits for it (D-62).
        for (int i = 1; i <= SWEEP_ROUNDS; ++i) {
            static_cast<void>(round(now + (i * INTERVAL_NS)));
            if (!value_somewhere(VALUE_8)) {
                return ::testing::AssertionFailure() << "after round " << i;
            }
            if (web != nullptr || !attaches_now(when)) {
                continue;
            }
            web = attached("web");
            if (web == nullptr || read(*web, "plant.level") != VALUE_8 ||
                web->status().final_waits_expired != 0) {
                return ::testing::AssertionFailure()
                       << "web did not restore the value after round " << i;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // web owns plant.level, writes VALUE_5, which a check writes to
    // web.bin, and leaves; its FINAL file is written once the next
    // generation retires this one.
    [[nodiscard]] ::testing::AssertionResult web_leaves_a_file() {
        start_host(moved_to_web(retained_set()));
        Attached web = attached("web");
        if (web == nullptr) {
            return ::testing::AssertionFailure() << "web did not attach";
        }
        write(*web, "plant.level", SCADA_TYPE_FLOAT64, VALUE_5);
        if (round(scada::monotonic_ns()).retain_written.size() != 1U) {
            return ::testing::AssertionFailure() << "web.bin was not written";
        }
        return ::testing::AssertionSuccess();  // web leaves here
    }

    [[nodiscard]] ::testing::AssertionResult change_to(const MoveCase& move,
                                                       const TagSet& target) {
        if (!move.live) {
            drop_host();
            start_host(target);
            if (move.second_change) {
                drop_host();
                start_host(with_web_extra(target));
            }
            return ::testing::AssertionSuccess();
        }
        std::string detail;
        if (!host().change(target, detail).ok() ||
            (move.second_change &&
             !host().change(with_web_extra(target), detail).ok())) {
            return ::testing::AssertionFailure() << detail;
        }
        return ::testing::AssertionSuccess();
    }

    // True when web should attach after the round just run.
    [[nodiscard]] bool attaches_now(WebAttaches when) {
        switch (when) {
            case WebAttaches::NEVER:
                return false;
            case WebAttaches::AFTER_FINAL:
                return file_of("io").final;
            case WebAttaches::AFTER_REMOVAL:
                for (std::uint64_t older = 1; older < host().generation();
                     ++older) {
                    if (std::filesystem::exists(generation_dir(older))) {
                        return false;
                    }
                }
                return true;
        }
        return false;
    }
};

// Decision D-269 (the lead's conditions on #344): the removal of a gone
// owner's file never runs before the adoption it must follow, on the
// restart path, after a second change before the first check, and with
// the new owner attaching at each point; io gone or keeping its other
// tags.
TEST_P(MoveSweep, AMovedValueIsOnFileAfterEveryCheckAndEndsInTheNewOwners) {
    run(GetParam());
}

std::vector<MoveCase> move_cases() {
    std::vector<MoveCase> cases;
    for (const bool live : {false, true}) {
        for (const bool second_change : {false, true}) {
            for (const bool io_stays : {false, true}) {
                for (const bool web_before : {false, true}) {
                    for (const WebAttaches web :
                         {WebAttaches::NEVER, WebAttaches::AFTER_FINAL,
                          WebAttaches::AFTER_REMOVAL}) {
                        cases.push_back({.live = live,
                                         .second_change = second_change,
                                         .io_stays = io_stays,
                                         .web_before = web_before,
                                         .web = web});
                    }
                }
            }
        }
    }
    return cases;
}

std::string case_name(const ::testing::TestParamInfo<MoveCase>& info) {
    std::string name;
    for (const char letter : describe_case(info.param)) {
        if (std::isalnum(static_cast<unsigned char>(letter)) != 0) {
            name += letter;
        }
    }
    return name;
}

INSTANTIATE_TEST_SUITE_P(EveryPath, MoveSweep,
                         ::testing::ValuesIn(move_cases()), case_name);

}  // namespace

// Decision D-62 (issue #96): a file written at a check is written again
// only K checks later, K = max(1, floor((1000 ms - W) / P) - 1) with the
// write budget W = 200 ms, so that a RETAIN_NOW change is handed to the
// writer within K * P plus less than one period of lateness of a check, on
// disk within 1 s, and a tag that flaps writes at most 60 s / (K * P) files a
// minute.
namespace {

constexpr std::int64_t A_SECOND_NS = 1'000 * NS_PER_MS;
constexpr std::int64_t A_MINUTE_NS = 60 * A_SECOND_NS;
constexpr std::int64_t FAST_CHECK_NS = 50 * NS_PER_MS;
constexpr std::int64_t LONGEST_CHECK_NS =
    std::int64_t{MAX_RETAIN_NOW_CHECK_MS} * NS_PER_MS;
constexpr std::int64_t SLOWER_CHECK_NS = 2 * A_SECOND_NS;
// A change, 1 ms after the check that wrote the file before it.
constexpr std::int64_t AFTER_A_WRITE_NS = NS_PER_MS;
// The changes each lateness pattern makes.
constexpr int CHANGES = 12;
// The checks a pattern may take for them; more is a failure.
constexpr std::int64_t MOST_CHECKS = 400;
// Multiplier of a hash that spreads the lateness of the checks.
constexpr std::int64_t SPREAD = 2'654'435'761;
// How much a slow storage adds to a write, by the clock of the writer.
constexpr std::int64_t SLOW_WRITE_NS = 1'500 * NS_PER_MS;

TEST(ChecksBetweenWrites, AreTheBoundLessTheBudgetOverThePeriodLessOne) {
    EXPECT_EQ(checks_between_writes(CHECK_NS), 2);          // 500 ms
    EXPECT_EQ(checks_between_writes(FAST_CHECK_NS), 15);    // 750 ms
    EXPECT_EQ(checks_between_writes(LONGEST_CHECK_NS), 1);  // 400 ms
    EXPECT_EQ(checks_between_writes(LONGEST_CHECK_NS + 1), 1);
    EXPECT_EQ(checks_between_writes(SLOWER_CHECK_NS), 1);
    // N3 of the review: a period that is not positive is taken as 1 ns.
    EXPECT_EQ(checks_between_writes(0), checks_between_writes(1));
    EXPECT_EQ(checks_between_writes(-1), checks_between_writes(1));
}

// K checks and one period of lateness leave the budget W for the write.
TEST(ChecksBetweenWrites, LeaveTheWriteBudgetOfTheSecond) {
    for (const std::int64_t period :
         {FAST_CHECK_NS, CHECK_NS, LONGEST_CHECK_NS}) {
        EXPECT_LE((checks_between_writes(period) + 1) * period,
                  RETAIN_NOW_BOUND_NS - RETAIN_WRITE_BUDGET_NS)
            << period;
    }
}

// How late the check `check` of a period `period` wakes, from 0 to
// period - 1.
using Lateness = std::int64_t (*)(std::int64_t check, std::int64_t period);

// The probe of the review: the check that wrote wakes as late as it can,
// the next ones on time.
std::int64_t late_then_on_time(std::int64_t check, std::int64_t period) {
    return check == 0 ? period - 1 : 0;
}
// Every other check as late as it can.
std::int64_t every_other_late(std::int64_t check, std::int64_t period) {
    return (check % 2) == 0 ? period - 1 : 0;
}
// Lateness spread over the period.
std::int64_t spread_late(std::int64_t check, std::int64_t period) {
    return (check * SPREAD) % period;
}

// The time of each write to the file of `owner` in a test of the bound.
class Rewrite : public Keeper {
protected:
    // Writes plant.mode (RETAIN_NOW) of `feeder`: GOOD with `value`, or BAD
    // with COMM_FAIL as a device that lost its link.
    static void flap_to(Attachment& feeder, bool bad, std::uint64_t value) {
        write_flagged(feeder, "plant.mode", value,
                      bad ? SCADA_QUALITY_BAD : SCADA_QUALITY_GOOD,
                      bad ? SCADA_FLAG_COMM_FAIL : 0);
    }

    // Checks every `period`, each late by `late`, and changes plant.mode
    // 1 ms after each check that wrote its file, CHANGES times. The longest
    // time from a change to the check that handed it to the writer, or -1
    // if the changes did not all reach the file within MOST_CHECKS checks.
    std::int64_t longest_change_to_submit(std::int64_t period, Lateness late) {
        start_host(retained_set());
        host().set_check_period(period);
        const Attached feeder = attached("io");
        if (feeder == nullptr) {
            ADD_FAILURE() << "io did not attach";
            return -1;
        }
        const std::int64_t base = scada::monotonic_ns();
        std::uint64_t value = 1;
        flap_to(*feeder, false, value);
        std::int64_t changed_at = base;
        std::int64_t longest = 0;
        int changes = 0;
        for (std::int64_t check = 0; check < MOST_CHECKS; ++check) {
            const std::int64_t check_at =
                base + (check * period) + late(check, period);
            if (round(check_at).retain_written.empty()) {
                continue;
            }
            if (value_in(file_of("io"), "plant.mode") != value) {
                ADD_FAILURE() << "the file does not hold the change";
                return -1;
            }
            longest = std::max(longest, check_at - changed_at);
            if (++changes == CHANGES) {
                return longest;
            }
            flap_to(*feeder, false, ++value);
            changed_at = check_at + AFTER_A_WRITE_NS;
        }
        return -1;
    }

    // The bound of contract 12 at checks of `period` that wake late by up
    // to period - 1 ns: a change is handed to the writer within K * P + P,
    // which leaves W of the second.
    void handed_over_within_the_bound(std::int64_t period) {
        const std::int64_t most = (checks_between_writes(period) + 1) * period;
        for (const Lateness late :
             {&late_then_on_time, &every_other_late, &spread_late}) {
            const std::int64_t took = longest_change_to_submit(period, late);
            EXPECT_GE(took, 0);
            EXPECT_LE(took, most);
            EXPECT_LE(took + RETAIN_WRITE_BUDGET_NS, RETAIN_NOW_BOUND_NS);
            drop_host();
            new_base();
        }
    }

    // An empty base directory, as after a reboot.
    void new_base() {
        std::filesystem::remove_all(base());
        EXPECT_EQ(::mkdir(base().c_str(), RETAIN_DIR_MODE), 0);
        EXPECT_EQ(::chmod(base().c_str(), RETAIN_DIR_MODE), 0);
    }

    // Flaps plant.mode at every check, ends `ends_bad`, and gives the last
    // state time to reach the file.
    void flap_and_end(bool ends_bad) {
        start_host(retained_set());
        const Attached feeder = attached("io");
        ASSERT_NE(feeder, nullptr);
        const std::int64_t now = scada::monotonic_ns();
        constexpr int FLAPS = 8;
        for (int i = 0; i < FLAPS; ++i) {
            flap_to(*feeder, (i % 2) != 0, VALUE_7);
            static_cast<void>(round(now + (i * CHECK_NS)));
        }
        flap_to(*feeder, ends_bad, VALUE_7);
        static_cast<void>(round(now + (FLAPS * CHECK_NS) + A_SECOND_NS));
        drop_host();
    }

    // Restores into a new base directory, as after a reboot; what plant.mode
    // holds then.
    scada_value restored_in_a_new_base() {
        new_base();
        start_host(retained_set());
        const Attached again = attached("io");
        scada_value value{};
        if (again != nullptr) {
            std::uint32_t handle = SCADA_INVALID_HANDLE;
            EXPECT_EQ(again->resolve("plant.mode", handle), SCADA_OK);
            EXPECT_EQ(again->read(handle, value), SCADA_OK);
        }
        return value;
    }
};

TEST_F(Rewrite, AFlappingRetainNowTagWritesAtMostOnceInKChecks) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    std::size_t written = 0;
    bool bad = false;
    // One flap at every check for a simulated minute: the worst case.
    for (std::int64_t at = now; at < now + A_MINUTE_NS; at += CHECK_NS) {
        flap_to(*feeder, bad, VALUE_7);
        written += round(at).retain_written.size();
        bad = !bad;
    }
    const auto bound = static_cast<std::size_t>(A_MINUTE_NS / GATE_NS);
    EXPECT_LE(written, bound);      // 120, against 240 at every check
    EXPECT_GE(written, bound - 1);  // it still writes as often as it may
}

TEST_F(Rewrite, AChangeIsHandedOverWithinTheBoundAtLateChecksOf250Ms) {
    handed_over_within_the_bound(CHECK_NS);
}

TEST_F(Rewrite, AChangeIsHandedOverWithinTheBoundAtLateChecksOf50Ms) {
    handed_over_within_the_bound(FAST_CHECK_NS);
}

TEST_F(Rewrite, AChangeIsHandedOverWithinTheBoundAtLateChecksOf400Ms) {
    handed_over_within_the_bound(LONGEST_CHECK_NS);
}

// The gate of D-62 holds back periodic writes only: a write it deferred is
// written at the stop.
TEST_F(Rewrite, AWriteTheGateDeferredIsWrittenAtTheFlush) {
    start_host(retained_set());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    flap_to(*feeder, false, VALUE_5);
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    flap_to(*feeder, false, VALUE_6);
    ASSERT_TRUE(round(now + CHECK_NS).retain_written.empty());  // deferred
    EXPECT_EQ(host().flush_retained().retain_written.size(), 1U);
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_6);
}

// ... and the FINAL file of an owner that left a retired generation is not
// held back by a write just before it.
TEST_F(Rewrite, AFinalFileIsNotHeldBackByAWriteJustBeforeIt) {
    start_host(retained_set());
    Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    drop_host();
    {
        // A file of io with a tag it no longer has: the new host writes the
        // file again at its first check.
        RetainFile gone;
        gone.values = {{"plant.gone", TagType::INT64, 1, 0}};
        const RetainClockSample clock = retain_clock_now();
        gone.written_time_ns = clock.realtime_ns;
        gone.written_boottime_ns = clock.boottime_ns;
        gone.boot_id = clock.boot_id;
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        ASSERT_TRUE(write_retain_file(directory.get(), "io", gone, detail).ok())
            << detail;
    }
    start_host(changed_set());
    const std::int64_t now = scada::monotonic_ns();
    ASSERT_EQ(round(now).retain_written.size(), 1U);
    EXPECT_FALSE(file_of("io").final);
    flap_to(*feeder, false, VALUE_6);
    feeder.reset();                                    // io leaves generation 1
    const CheckReport report = round(now + CHECK_NS);  // one check later
    ASSERT_EQ(report.retain_written.size(), 1U);
    EXPECT_TRUE(report.retain_written[0].final);
    const RetainFile file = file_of("io");
    EXPECT_TRUE(file.final);
    EXPECT_EQ(value_in(file, "plant.mode"), VALUE_6);
}

// After a flap, a restart restores what D-45 says of the last state on
// file: nothing after BAD, the value after GOOD.
TEST_F(Rewrite, ARestartAfterAFlapThatEndsBadRestoresNothing) {
    flap_and_end(true);
    const scada_value value = restored_in_a_new_base();
    EXPECT_EQ(value.quality, SCADA_QUALITY_BAD);
    EXPECT_EQ(value.quality_flags, SCADA_FLAG_NOT_INIT);
}

TEST_F(Rewrite, ARestartAfterAFlapThatEndsGoodRestoresTheValue) {
    flap_and_end(false);
    const scada_value value = restored_in_a_new_base();
    EXPECT_EQ(value.value, VALUE_7);
    EXPECT_EQ(value.quality, SCADA_QUALITY_UNCERTAIN);
    EXPECT_EQ(value.quality_flags, SCADA_FLAG_RESTORED);
}

// Storage whose writes take SLOW_WRITE_NS longer while it is slow, by the
// clock the writer reads (RetainFileOps::now_mono_ns); the calls themselves
// are the system's.
// The file system as it is, counting what each pass of the keeper's look
// at the retain directory read (decision D-279, the single pass).
class CountedReads final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }
    void note_pass(std::size_t files_read) noexcept override {
        const std::scoped_lock lock(mutex_);
        try {
            passes_.push_back(files_read);
        } catch (const std::bad_alloc&) {
            lost_ = true;
        }
    }

    [[nodiscard]] std::vector<std::size_t> passes() {
        const std::scoped_lock lock(mutex_);
        EXPECT_FALSE(lost_);
        return passes_;
    }

private:
    std::mutex mutex_;
    std::vector<std::size_t> passes_;
    bool lost_ = false;
};

// Decision D-279 (the lead's condition): the start's load and a check's
// adoption each read every file once, for every owner, not once per owner.
TEST_F(MovedKeeper, EachPassReadsEachFileOnceForEveryOwner) {
    {
        const Fd directory = scada::tag::testing::open_directory(retain());
        std::string detail;
        for (const char* owner : {"io", "web", "old"}) {
            RetainFile file;
            file.values = {{"plant.level", TagType::FLOAT64, VALUE_7, 0}};
            ASSERT_TRUE(
                write_retain_file(directory.get(), owner, file, detail).ok())
                << detail;
        }
    }
    CountedReads counted;
    const TagSet both = level_to_web(retained_set());  // io and web own tags
    start_host(both, &counted);
    const std::int64_t now = scada::monotonic_ns();
    static_cast<void>(round(now));
    const std::vector<std::size_t> passes = counted.passes();
    ASSERT_GE(passes.size(), 2U);  // the start's load, the check's adoption
    for (const std::size_t files : passes) {
        EXPECT_EQ(files, 3U);
    }
}

class SlowStorage final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        if (slow_.load()) {
            added_.fetch_add(SLOW_WRITE_NS);
        }
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }
    std::int64_t now_mono_ns() noexcept override {
        return scada::monotonic_ns() + added_.load();
    }

    void set_slow(bool slow) noexcept { slow_.store(slow); }

private:
    std::atomic<bool> slow_{true};
    std::atomic<std::int64_t> added_{0};
};

std::size_t late_reports(const CheckReport& report) {
    return static_cast<std::size_t>(std::ranges::count_if(
        report.retain_problems, [](const RetainProblem& problem) {
            return problem.kind == RetainProblemKind::RETAIN_NOW_LATE &&
                   problem.subject == "io";
        }));
}

// B3 of the review: a RETAIN_NOW change that reaches the disk after 1 s is
// reported, once until one is within the bound again.
TEST_F(Keeper, ALateRetainNowWriteIsReportedOnceUntilOneIsInTime) {
    SlowStorage storage;
    start_host(retained_set(), &storage);
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    EXPECT_EQ(late_reports(round(now)), 1U);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    EXPECT_EQ(late_reports(round_after_the_gate(now)), 0U);  // once
    storage.set_slow(false);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_7);
    EXPECT_EQ(late_reports(round_after_the_gate(now + GATE_NS)), 0U);
    storage.set_slow(true);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_8);
    EXPECT_EQ(late_reports(round_after_the_gate(now + (2 * GATE_NS))), 1U);
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_8);
}

// Storage that holds the next write in its directory fsync until released,
// and lets it take HELD_WRITE_NS longer by the clock the writer reads.
class HeldStorage final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        {
            std::unique_lock lock(mutex_);
            if (hold_next_) {
                hold_next_ = false;
                held_ = true;
                changed_.notify_all();
                changed_.wait(lock, [this] { return !held_; });
                added_.fetch_add(HELD_WRITE_NS);
            }
        }
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }
    std::int64_t now_mono_ns() noexcept override {
        return scada::monotonic_ns() + added_.load();
    }

    void hold_next() {
        const std::scoped_lock lock(mutex_);
        hold_next_ = true;
    }
    // Waits, at most `limit`, until a write is held.
    [[nodiscard]] bool wait_held(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return held_; });
    }
    void release() {
        {
            const std::scoped_lock lock(mutex_);
            held_ = false;
        }
        changed_.notify_all();
    }

    static constexpr std::int64_t HELD_WRITE_NS = 400 * NS_PER_MS;

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool hold_next_ = false;  // guarded by mutex_
    bool held_ = false;       // guarded by mutex_
    std::atomic<std::int64_t> added_{0};
};

// Storage whose next file, or the next file of one owner, takes longer to
// create than the writer's bound of RETAIN_WAIT_LIMIT, as on a runner whose
// disk stalls (#434); and that can refuse to create one owner's files.
class StalledStorage final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        if (!failing_.empty() && name.find(failing_) != std::string::npos) {
            return EIO;
        }
        if (stall_next_.exchange(false) ||
            (!stalling_.empty() && name.find(stalling_) != std::string::npos &&
             !stalled_once_.exchange(true))) {
            std::this_thread::sleep_for(STALL);
        }
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }

    void stall_next() { stall_next_ = true; }
    // The first file whose name holds `file`, such as "web.bin", stalls; set
    // before the host writes.
    void stall_first(std::string file) { stalling_ = std::move(file); }
    // Every file whose name holds `file` fails with EIO; set before the
    // host writes.
    void fail(std::string file) { failing_ = std::move(file); }

    static constexpr std::chrono::milliseconds STALL =
        RETAIN_WAIT_LIMIT + std::chrono::milliseconds(500);

private:
    std::atomic<bool> stall_next_{false};
    std::atomic<bool> stalled_once_{false};
    std::string stalling_;  // set before the writer thread reads it
    std::string failing_;   // set before the writer thread reads it
};

// A keeper on StalledStorage. The host, and its writer thread, end in
// TearDown, before the storage they use: a test that fails while a write
// is still stalled then fails, rather than leaving the thread on a storage
// that is gone.
class StalledKeeper : public Keeper {
protected:
    void TearDown() override {
        drop_host();
        Keeper::TearDown();
    }

    [[nodiscard]] StalledStorage& storage() { return storage_; }

private:
    StalledStorage storage_;
};

// #434: a round waits until the writer has finished the files its check
// gave it, also past RETAIN_WAIT_LIMIT, and its report has neither the
// bound nor a WRITER_BOUND problem once the write is done.
TEST_F(StalledKeeper, ARoundWaitsForAWriteSlowerThanTheWriterBound) {
    start_host(retained_set(), &storage());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    storage().stall_next();
    const CheckReport report = round(scada::monotonic_ns());
    EXPECT_TRUE(has_file("io"));
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_5);
    EXPECT_FALSE(report.retain_writer_bound_reached);
    EXPECT_EQ(std::ranges::count(report.retain_problems,
                                 RetainProblemKind::WRITER_BOUND,
                                 &RetainProblem::kind),
              0);
    EXPECT_TRUE(std::ranges::any_of(
        report.retain_written,
        [](const RetainWrite& written) { return written.owner == "io"; }));
}

// The report of a round that waited past the bound while io's file failed:
// io's WRITE_FAILED once, and neither WRITER_BOUND nor the flag.
::testing::AssertionResult keeps_io_failure_only(const CheckReport& report) {
    const auto io_failed = [](const RetainProblem& problem) {
        return problem.kind == RetainProblemKind::WRITE_FAILED &&
               problem.subject.find("io") != std::string::npos;
    };
    const auto bound = [](const RetainProblem& problem) {
        return problem.kind == RetainProblemKind::WRITER_BOUND;
    };
    const auto failures =
        std::ranges::count_if(report.retain_problems, io_failed);
    const auto bounds = std::ranges::count_if(report.retain_problems, bound);
    if (failures != 1 || bounds != 0 || report.retain_writer_bound_reached) {
        return ::testing::AssertionFailure()
               << failures << " failures of io.bin, " << bounds
               << " WRITER_BOUND, flag " << report.retain_writer_bound_reached;
    }
    return ::testing::AssertionSuccess();
}

// #434: a round that waits past the bound keeps every other problem of its
// earlier waits: here io's file fails while web's stalls, so the first wait
// reports io's failure and reaches the bound; the round's report has that
// failure, web's write and no WRITER_BOUND (the review of PR 436).
TEST_F(StalledKeeper, ARoundKeepsTheOtherProblemsOfItsEarlierWaits) {
    storage().fail("io.bin");
    storage().stall_first("web.bin");
    start_host(level_moved_to_web(retained_set()), &storage());
    const Attached io_owner = attached("io");
    const Attached web_owner = attached("web");
    ASSERT_TRUE(io_owner != nullptr && web_owner != nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    write(*web_owner, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    EXPECT_TRUE(keeps_io_failure_only(round(scada::monotonic_ns())));
    EXPECT_TRUE(has_file("web"));
    EXPECT_FALSE(has_file("io"));
}

// #434: one check and one bounded wait, as scada-tagd makes them, report
// a write that outlasts RETAIN_WAIT_LIMIT: the flag and the WRITER_BOUND
// problem, before the file is there. A round used to drop the flag.
TEST_F(StalledKeeper, ARoundWithOneWaitReportsTheWriterBound) {
    start_host(retained_set(), &storage());
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    storage().stall_next();
    const CheckReport report = round_with_one_wait(scada::monotonic_ns());
    EXPECT_TRUE(report.retain_writer_bound_reached);
    EXPECT_EQ(std::ranges::count(report.retain_problems,
                                 RetainProblemKind::WRITER_BOUND,
                                 &RetainProblem::kind),
              1);
    EXPECT_FALSE(has_file("io"));
    static_cast<void>(host().wait_retained_written());
    EXPECT_TRUE(has_file("io"));
}

// F1 of the review of #111: at K = 1 (P = 400 ms) a write can still be in
// flight when the next is handed over. Each is measured from its own change
// on its own result: about 800 ms each here, where measuring the second from
// the first change gave 1,200 ms and a false report.
TEST_F(Keeper, AWriteInFlightAndTheNextAreEachMeasuredOnTheirOwnResult) {
    HeldStorage storage;
    start_host(retained_set(), &storage);
    host().set_check_period(LONGEST_CHECK_NS);  // K = 1
    const Attached feeder = attached("io");
    ASSERT_NE(feeder, nullptr);
    const std::int64_t now = scada::monotonic_ns();
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    std::size_t late = late_reports(round(now));
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_6);  // change A
    storage.hold_next();
    late += late_reports(host().check(now + LONGEST_CHECK_NS));
    ASSERT_TRUE(storage.wait_held(std::chrono::seconds(5)));
    write(*feeder, "plant.mode", SCADA_TYPE_INT64, VALUE_7);  // change B
    late += late_reports(host().check(now + (2 * LONGEST_CHECK_NS)));
    storage.release();
    const CheckReport written = host().wait_retained_written();
    late += late_reports(written);
    EXPECT_EQ(written.retain_written.size(), 2U);  // A and B, not replaced
    EXPECT_EQ(late, 0U);
    EXPECT_EQ(value_in(file_of("io"), "plant.mode"), VALUE_7);
}

// Storage whose files holding `file` fail with EIO while it is on, as a full
// or broken disk would; switched off, they are written again (D-402).
class SwitchedStorage final : public RetainFileOps {
public:
    explicit SwitchedStorage(std::string file) : file_(std::move(file)) {}

    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        if (on_.load() && name.find(file_) != std::string::npos) {
            return EIO;
        }
        return system_retain_file_ops().create(dir_fd, name, out);
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return system_retain_file_ops().rename(dir_fd, from, target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return system_retain_file_ops().unlink(dir_fd, name);
    }

    void fail(bool enabled) { on_.store(enabled); }
    // The writer takes the result of the next write of the file as lost
    // (D-402).
    void lose_next() { lose_.store(true); }

    bool result_lost(const std::string& owner) noexcept override {
        return file_.starts_with(owner + ".") && lose_.exchange(false);
    }

private:
    const std::string file_;
    std::atomic<bool> on_{false};
    std::atomic<bool> lose_{false};
};

// sys.proc.tagd.retain.<process>.failing and .write_failures (tag database
// 12, configuration schemas 12.5; D-402): owned by `tagd`, per process, from
// the writes of the retained files of the process's owners.
class RetainHealth : public Keeper {
protected:
    // `io` and `web` each own a retained tag; `tagd` owns the four tags.
    [[nodiscard]] static TagSet health_set() {
        TagSet set = level_moved_to_web(retained_set());
        set.owners.push_back(
            {.name = "tagd",
             .process = "tagd",
             .change_ring_capacity = MIN_CHANGE_RING_CAPACITY});
        for (const std::string_view process : {"io", "web"}) {
            const std::string base =
                "sys.proc.tagd.retain." + std::string(process);
            set.tags.push_back({.name = base + ".failing",
                                .owner = "tagd",
                                .type = TagType::BOOL});
            set.tags.push_back({.name = base + ".write_failures",
                                .owner = "tagd",
                                .type = TagType::UINT64});
        }
        return set;
    }

    void TearDown() override {
        drop_host();
        Keeper::TearDown();
    }

    // A round, then a check, which writes the tags from what the round's
    // writes found.
    void look() {
        static_cast<void>(round(scada::monotonic_ns()));
        static_cast<void>(host().check(scada::monotonic_ns()));
    }

    // Looks until the tags of `process` read so, within a bound: a file that
    // failed is written again once RETAIN_RETRY_INTERVAL_NS has passed.
    ::testing::AssertionResult comes_to(std::string_view process, bool failing,
                                        std::uint64_t failures) {
        const auto end = std::chrono::steady_clock::now() + RETRY_BOUND;
        ::testing::AssertionResult now = reads(process, failing, failures);
        while (!now && std::chrono::steady_clock::now() < end) {
            look();
            now = reads(process, failing, failures);
        }
        return now;
    }
    static constexpr std::chrono::seconds RETRY_BOUND{5};

    // `name` as a process reads it, with scada-tagd's heartbeat fresh.
    [[nodiscard]] scada_value read_value(std::string_view name) {
        host().heartbeat(scada::monotonic_ns());
        const Attached reader = observer();
        scada_value value{};
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        if (reader == nullptr || reader->resolve(name, handle) != SCADA_OK) {
            ADD_FAILURE() << "cannot read " << name;
            return value;
        }
        EXPECT_EQ(reader->read(handle, value), SCADA_OK);
        return value;
    }

    // The two tags of `process` read GOOD, `failing` and `failures`.
    ::testing::AssertionResult reads(std::string_view process, bool failing,
                                     std::uint64_t failures) {
        const std::string base = "sys.proc.tagd.retain." + std::string(process);
        const scada_value flag = read_value(base + ".failing");
        const scada_value count = read_value(base + ".write_failures");
        if (flag.quality != SCADA_QUALITY_GOOD ||
            count.quality != SCADA_QUALITY_GOOD ||
            flag.value != (failing ? 1U : 0U) || count.value != failures) {
            return ::testing::AssertionFailure()
                   << process << ": failing " << flag.value << " quality "
                   << int{flag.quality} << ", write_failures " << count.value
                   << " quality " << int{count.quality};
        }
        return ::testing::AssertionSuccess();
    }

    [[nodiscard]] SwitchedStorage& storage() { return storage_; }

private:
    SwitchedStorage storage_{"io.bin"};
};

// At the first check, before anything was written, every process's tags
// read GOOD: not failing, no failure.
TEST_F(RetainHealth, TheTagsReadGoodAtTheFirstCheck) {
    start_host(health_set(), &storage());
    look();
    EXPECT_TRUE(reads("io", false, 0));
    EXPECT_TRUE(reads("web", false, 0));
}

// A write of io's file that fails makes io failing, and is counted; web,
// whose file is written, is not. Once io's file is written again, io is no
// longer failing, and its count stays.
TEST_F(RetainHealth, AFailedWriteIsFailingUntilAWriteSucceeds) {
    storage().fail(true);
    start_host(health_set(), &storage());
    const Attached io_owner = attached("io");
    const Attached web_owner = attached("web");
    ASSERT_TRUE(io_owner != nullptr && web_owner != nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    write(*web_owner, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    look();
    EXPECT_TRUE(reads("io", true, 1));
    EXPECT_TRUE(reads("web", false, 0));
    EXPECT_TRUE(has_file("web"));
    EXPECT_FALSE(has_file("io"));
    storage().fail(false);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_7);
    EXPECT_TRUE(comes_to("io", false, 1));
    EXPECT_TRUE(has_file("io"));
}

// A generation change keeps what the keeper knows: the new generation's
// tags, resolved again, read failing with the count from before at their
// first check, and nothing is lost for want of a write in the new one.
TEST_F(RetainHealth, AGenerationChangeKeepsTheState) {
    storage().fail(true);
    start_host(health_set(), &storage());
    const Attached io_owner = attached("io");
    ASSERT_NE(io_owner, nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    look();
    ASSERT_TRUE(reads("io", true, 1));
    TagSet next = health_set();
    next.tags.push_back(
        {.name = "plant.extra", .owner = "web", .type = TagType::BOOL});
    std::string detail;
    ASSERT_TRUE(host().change(next, detail).ok()) << detail;
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_TRUE(reads("io", true, 1));
    EXPECT_TRUE(reads("web", false, 0));
}

// A write whose result the writer lost (it had no memory to record it) is
// taken as failed, on the safe side: io reads failing and counted, and
// clears once its file is written again. Every file waited for when a loss
// is seen counts, so web writes only after it: web is not touched (the
// systems reviewer on PR 653; D-402).
TEST_F(RetainHealth, ALostResultIsFailingUntilAWriteSucceeds) {
    storage().lose_next();
    start_host(health_set(), &storage());
    const Attached io_owner = attached("io");
    const Attached web_owner = attached("web");
    ASSERT_TRUE(io_owner != nullptr && web_owner != nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    EXPECT_TRUE(comes_to("io", true, 1));
    write(*web_owner, "plant.level", SCADA_TYPE_FLOAT64, VALUE_6);
    look();
    EXPECT_TRUE(comes_to("web", false, 0));
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_7);
    EXPECT_TRUE(comes_to("io", false, 1));
    EXPECT_TRUE(has_file("io"));
}

// The system's file calls never lose a result (D-402).
TEST(RetainFileOpsTest, TheSystemsCallsNeverLoseAResult) {
    EXPECT_FALSE(system_retain_file_ops().result_lost("io"));
}

// Without a retain directory nothing reaches a disk: every process reads
// failing, GOOD, with no write counted, and scada-tagd says why once
// (SCADA's condition on PR 653; D-402).
TEST_F(RetainHealth, WithoutARetainDirectoryEveryProcessIsFailing) {
    use_retain_dir({});
    start_host(health_set());
    const Attached io_owner = attached("io");
    ASSERT_NE(io_owner, nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    std::vector<RetainProblem> problems;
    for (int each = 0; each < 2; ++each) {
        for (CheckReport report : {round(scada::monotonic_ns()),
                                   host().check(scada::monotonic_ns())}) {
            problems.insert(problems.end(), report.retain_problems.begin(),
                            report.retain_problems.end());
        }
    }
    EXPECT_TRUE(reads("io", true, 0));
    EXPECT_TRUE(reads("web", true, 0));
    const auto said =
        std::ranges::count_if(problems, [](const RetainProblem& problem) {
            return problem.subject == "retain directory" &&
                   problem.kind == RetainProblemKind::WRITE_FAILED;
        });
    EXPECT_EQ(said, 1) << "the record is said once";
}

// Each failed write is counted, not each episode: two writes that fail are
// two, and io stays failing between them.
TEST_F(RetainHealth, EachFailedWriteIsCounted) {
    storage().fail(true);
    start_host(health_set(), &storage());
    const Attached io_owner = attached("io");
    ASSERT_NE(io_owner, nullptr);
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_5);
    look();
    EXPECT_TRUE(reads("io", true, 1));
    write(*io_owner, "plant.mode", SCADA_TYPE_INT64, VALUE_6);
    EXPECT_TRUE(comes_to("io", true, 2));
}

}  // namespace
