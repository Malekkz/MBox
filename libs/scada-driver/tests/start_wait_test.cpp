// How a driver started from the version store waits (the review of 8a-3,
// Q1, B1): the back-off and the meaning of each attach result.

#include "../src/start_wait.h"

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/load.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <string>
#include <string_view>

namespace scada::driver::detail {
namespace {

constexpr std::int64_t SECOND = 1'000'000'000;

TEST(StartWait, TheBackOffDoublesFromOneSecondToTen) {
    EXPECT_EQ(next_backoff_ns(0), FIRST_BACKOFF_NS);
    EXPECT_EQ(next_backoff_ns(FIRST_BACKOFF_NS), 2 * SECOND);
    EXPECT_EQ(next_backoff_ns(2 * SECOND), 4 * SECOND);
    EXPECT_EQ(next_backoff_ns(4 * SECOND), 8 * SECOND);
    EXPECT_EQ(next_backoff_ns(8 * SECOND), MAX_BACKOFF_NS);
    EXPECT_EQ(next_backoff_ns(MAX_BACKOFF_NS), MAX_BACKOFF_NS);
    EXPECT_EQ(next_backoff_ns(INT64_MAX), MAX_BACKOFF_NS);
    EXPECT_EQ(FIRST_BACKOFF_NS, SECOND);
    EXPECT_EQ(MAX_BACKOFF_NS, 10 * SECOND);
}

TEST(StartWait, ATagDatabaseNotReadyIsWaitedFor) {
    EXPECT_EQ(attach_verdict(SCADA_OK, 0), AttachVerdict::ATTACHED);
    // No base directory or no `current`; a generation not running yet.
    EXPECT_EQ(attach_verdict(SCADA_E_IO, ENOENT), AttachVerdict::WAIT);
    EXPECT_EQ(attach_verdict(SCADA_E_IO, EAGAIN), AttachVerdict::WAIT);
    EXPECT_EQ(attach_verdict(SCADA_E_RETIRING, 0), AttachVerdict::WAIT);
    EXPECT_EQ(attach_verdict(SCADA_E_TAGD_DOWN, 0), AttachVerdict::WAIT);
}

// Not in the process table: no channel in this generation (CS 13.7, B1).
TEST(StartWait, AProcessNotInTheTableIsIdle) {
    EXPECT_EQ(attach_verdict(SCADA_E_NOT_FOUND, 0), AttachVerdict::IDLE);
}

TEST(StartWait, AnythingElseIsAFault) {
    EXPECT_EQ(attach_verdict(SCADA_E_IO, ENOSPC), AttachVerdict::FAULT);
    EXPECT_EQ(attach_verdict(SCADA_E_PERMISSION, 0), AttachVerdict::FAULT);
    EXPECT_EQ(attach_verdict(SCADA_E_BUSY, 0), AttachVerdict::FAULT);
    EXPECT_EQ(attach_verdict(SCADA_E_LAYOUT, 0), AttachVerdict::FAULT);
    EXPECT_EQ(attach_verdict(SCADA_E_INVALID, 0), AttachVerdict::FAULT);
}

// D-266, the lead's review of PR 350: the record of what an attach did with
// the retained values is INFO when nothing went wrong, also with values
// restored or ages unknown, and WARNING when a FINAL wait ran out, a retain
// file was rejected, the retain directory could not be used, or a restore
// was ambiguous (D-279).
TEST(StartWait, TheRetainedRecordIsInfoWhenNothingWentWrong) {
    scada_retain_status_t status{};
    EXPECT_EQ(retained_log_level(status), LogLevel::INFO);
    status.values_restored = 3;
    status.ages_unknown = 1;
    EXPECT_EQ(retained_log_level(status), LogLevel::INFO);
}

TEST(StartWait, TheRetainedRecordIsAWarningForEachKindOfTrouble) {
    scada_retain_status_t expired{};
    expired.final_waits_expired = 1;
    EXPECT_EQ(retained_log_level(expired), LogLevel::WARNING);
    scada_retain_status_t rejected{};
    rejected.files_rejected = 1;
    EXPECT_EQ(retained_log_level(rejected), LogLevel::WARNING);
    scada_retain_status_t unusable{};
    unusable.directory_unusable = 1;
    EXPECT_EQ(retained_log_level(unusable), LogLevel::WARNING);
    // D-279: a value restored where no file was provably later.
    scada_retain_status_t ambiguous{};
    ambiguous.ambiguous_restores = 1;
    EXPECT_EQ(retained_log_level(ambiguous), LogLevel::WARNING);
}

// D-292: out of memory at a reload passes and is retried; any other
// failure refuses the new configuration.
TEST(StartWait, OnlyOutOfMemoryAtAReloadPasses) {
    EXPECT_TRUE(reload_failure_passes(
        Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"}));
    EXPECT_FALSE(reload_failure_passes(
        Status{StatusCode::INVALID_ARGUMENT, "a plan the reload refuses"}));
    EXPECT_FALSE(reload_failure_passes(
        Status{StatusCode::FAILED_PRECONDITION, "not built"}));
    EXPECT_FALSE(
        reload_failure_passes(Status{StatusCode::UNAVAILABLE, "unavailable"}));
}

// The owner's rulings 10A and 12A on #301 (D-292): a store that cannot be
// opened, memory that ran out and an I/O error on the file pass; a file of
// another `config_id`, or one that cannot be held otherwise, refuses the
// reload.
TEST(StartWait, AHoldThatFailsPassesForTheStoreMemoryOrAnIoError) {
    const Status store_opened{};
    const Status file_held{};
    const Status store_down{StatusCode::IO_ERROR, "store"};
    const Status no_memory{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    const Status unreadable{StatusCode::IO_ERROR, "file"};
    const Status not_regular{StatusCode::DATA_CORRUPT, "not a regular file"};

    const HoldVerdict held = hold_verdict(store_opened, file_held, true);
    EXPECT_TRUE(held.held);
    EXPECT_TRUE(held.reason.empty());

    const HoldVerdict store = hold_verdict(store_down, file_held, true);
    EXPECT_FALSE(store.held);
    EXPECT_TRUE(store.passes);
    EXPECT_EQ(store.reason, "the store cannot be opened");

    const HoldVerdict memory = hold_verdict(store_opened, no_memory, false);
    EXPECT_FALSE(memory.held);
    EXPECT_TRUE(memory.passes);
    EXPECT_EQ(memory.reason, "out of memory");

    const HoldVerdict file = hold_verdict(store_opened, unreadable, false);
    EXPECT_FALSE(file.held);
    EXPECT_TRUE(file.passes);
    EXPECT_EQ(file.reason,
              "the running configuration's file cannot be read now");

    const HoldVerdict damaged = hold_verdict(store_opened, not_regular, false);
    EXPECT_FALSE(damaged.held);
    EXPECT_FALSE(damaged.passes);

    const HoldVerdict other = hold_verdict(store_opened, file_held, false);
    EXPECT_FALSE(other.held);
    EXPECT_FALSE(other.passes);
    EXPECT_EQ(other.reason,
              "the running configuration's file is of another config_id");
}

// The verdict on a store that failed to open with `code`, the running
// file being held.
HoldVerdict store_verdict(StatusCode code) {
    return hold_verdict(Status{code, "store"}, Status{}, true);
}

// That verdict holds nothing, passes as `passes` says, and gives a reason.
void expect_store_verdict(StatusCode code, bool passes) {
    const HoldVerdict verdict = store_verdict(code);
    EXPECT_FALSE(verdict.held) << to_string(code);
    EXPECT_EQ(verdict.passes, passes) << to_string(code);
    EXPECT_FALSE(verdict.reason.empty()) << to_string(code);
}

// The verdict on a hold whose open failed with `error`, the store opened,
// holds nothing, passes as `passes` says, and gives a reason.
void expect_errno_verdict(int error, bool passes) {
    const HoldVerdict verdict =
        hold_verdict(Status{}, hold_open_status(error), false);
    EXPECT_FALSE(verdict.held) << error;
    EXPECT_EQ(verdict.passes, passes) << error;
    EXPECT_FALSE(verdict.reason.empty()) << error;
}

// The owner's ruling Q14 on #301, narrowing 10A: a store that cannot be
// opened passes for an I/O error or exhaustion only, as the load's
// passing(); denied, missing, not a directory or anything else refuses.
TEST(StartWait, AStoreNotOpenedPassesOnlyForIoOrExhaustion) {
    for (const StatusCode passing :
         {StatusCode::IO_ERROR, StatusCode::RESOURCE_EXHAUSTED}) {
        expect_store_verdict(passing, true);
        EXPECT_EQ(store_verdict(passing).reason, "the store cannot be opened");
    }
    for (const StatusCode refusing :
         {StatusCode::PERMISSION_DENIED, StatusCode::NOT_FOUND,
          StatusCode::FAILED_PRECONDITION, StatusCode::UNAVAILABLE,
          StatusCode::DATA_CORRUPT}) {
        expect_store_verdict(refusing, false);
    }
}

// The review of PR 429: the hold's errno reaches the verdict as the load's
// does. EIO, ENOMEM, EMFILE and ENFILE pass; EACCES, ENOENT and ELOOP
// refuse.
TEST(StartWait, AHoldsErrnoPassesAsTheLoadsDoes) {
    for (const int passing : {EIO, ENOMEM, EMFILE, ENFILE}) {
        expect_errno_verdict(passing, true);
    }
    EXPECT_EQ(hold_verdict(Status{}, hold_open_status(ENFILE), false).reason,
              "no file descriptor is free");
    for (const int refusing : {EACCES, ENOENT, ELOOP}) {
        expect_errno_verdict(refusing, false);
    }
}

// An allocator with no memory, as at the start that failed out of memory.
template <class T>
struct NoMemory {
    using value_type = T;  // NOLINT(readability-identifier-naming)
    NoMemory() = default;
    template <class U>
    explicit NoMemory(const NoMemory<U>& /*other*/) noexcept {}
    [[noreturn]] static T* allocate(std::size_t /*count*/) {
        throw std::bad_alloc();
    }
    static void deallocate(T* /*pointer*/, std::size_t /*count*/) noexcept {}
    friend bool operator==(const NoMemory& /*a*/,
                           const NoMemory& /*b*/) noexcept {
        return true;
    }
};

using NoMemoryString =
    std::basic_string<char, std::char_traits<char>, NoMemory<char>>;

// The C++ review of PR 429: the recovery's REASON is never empty, out of
// memory least of all, the case 11B logs it for.
TEST(StartWait, TheStartFailedReasonIsTheMessageWithThePrefix) {
    std::string out;
    EXPECT_EQ(start_failed_reason(out, "out of memory"),
              "the start failed: out of memory");
    EXPECT_EQ(start_failed_reason(out, ""), "the start failed");
}

TEST(StartWait, TheStartFailedReasonWithoutMemoryIsTheMessage) {
    NoMemoryString out;
    EXPECT_EQ(start_failed_reason(out, "out of memory (test)"),
              "out of memory (test)");
    EXPECT_EQ(start_failed_reason(out, ""), "the start failed");
    EXPECT_TRUE(out.empty());
}

// D-320 (#442): only a store present but unusable refuses; an I/O error or
// exhaustion idles in the failing episode; NOT_FOUND and the rest idle.
// PERMISSION_DENIED is tested here: the root preset bypasses permissions.
TEST(StartWait, TheStoreOpenVerdictOfEachCode) {
    EXPECT_EQ(store_open_verdict(StatusCode::FAILED_PRECONDITION),
              StoreOpenVerdict::REFUSE_UNUSABLE);
    EXPECT_EQ(store_open_verdict(StatusCode::PERMISSION_DENIED),
              StoreOpenVerdict::REFUSE_UNUSABLE);
    EXPECT_EQ(store_open_verdict(StatusCode::IO_ERROR),
              StoreOpenVerdict::IDLE_PASSING);
    EXPECT_EQ(store_open_verdict(StatusCode::RESOURCE_EXHAUSTED),
              StoreOpenVerdict::IDLE_PASSING);
    for (const StatusCode code :
         {StatusCode::OK, StatusCode::INVALID_ARGUMENT,
          StatusCode::OUT_OF_RANGE, StatusCode::NOT_FOUND,
          StatusCode::ALREADY_EXISTS, StatusCode::UNAVAILABLE,
          StatusCode::TIMEOUT, StatusCode::DATA_CORRUPT,
          StatusCode::UNSUPPORTED, StatusCode::INTERNAL}) {
        EXPECT_EQ(store_open_verdict(code), StoreOpenVerdict::IDLE)
            << to_string(code);
    }
}

constexpr std::int64_t PERIOD = 600 * SECOND;

// D-320 (#432): the WARNING is due a period after the first failure, then
// every period from when it was logged; COUNT counts every failure and the
// first wall time stays.
TEST(FailingEpisode, TheWarningRepeatsEveryPeriodWithTheFirstTime) {
    FailingEpisode episode(PERIOD);
    EXPECT_FALSE(episode.active());
    EXPECT_EQ(episode.due_ns(), std::numeric_limits<std::int64_t>::max());
    EXPECT_FALSE(episode.warning_due(PERIOD * 4));
    constexpr std::int64_t WALL = 1'700'000'000 * SECOND;
    EXPECT_TRUE(episode.failed("EIO", "a", 100, WALL));
    EXPECT_TRUE(episode.active());
    EXPECT_FALSE(episode.failed("EIO", "a", 200, WALL + 100));
    EXPECT_EQ(episode.count(), 2U);
    EXPECT_EQ(episode.first_wall_ns(), WALL);
    EXPECT_EQ(episode.due_ns(), 100 + PERIOD);
    EXPECT_FALSE(episode.warning_due(100 + PERIOD - 1));
    EXPECT_TRUE(episode.warning_due(100 + PERIOD));
    EXPECT_FALSE(episode.warning_due(100 + PERIOD));
    EXPECT_EQ(episode.due_ns(), 100 + 2 * PERIOD);
    // Late: the next is a period after this one, with no burst.
    EXPECT_TRUE(episode.warning_due(100 + 5 * PERIOD));
    EXPECT_FALSE(episode.warning_due(100 + 5 * PERIOD + 1));
    EXPECT_EQ(episode.due_ns(), 100 + 6 * PERIOD);
    EXPECT_FALSE(episode.failed("ENOMEM", "b", 300, WALL + 200));
    EXPECT_EQ(episode.count(), 3U);
    EXPECT_EQ(episode.first_wall_ns(), WALL);
    EXPECT_EQ(episode.reason(), "ENOMEM");
    EXPECT_EQ(episode.config_id(), "b");
    EXPECT_TRUE(episode.end());
    EXPECT_FALSE(episode.active());
    EXPECT_EQ(episode.count(), 0U);
    EXPECT_FALSE(episode.end());
    EXPECT_FALSE(episode.warning_due(100 + 6 * PERIOD));
}

// The end is logged only after a WARNING: an episode shorter than a period
// ends silently, and the next one starts afresh.
TEST(FailingEpisode, AnEpisodeWithoutAWarningEndsSilently) {
    FailingEpisode episode(PERIOD);
    EXPECT_TRUE(episode.failed("EIO", "a", 0, SECOND));
    EXPECT_FALSE(episode.warning_due(PERIOD - 1));
    EXPECT_FALSE(episode.end());
    EXPECT_TRUE(episode.failed("EIO", "a", 2 * PERIOD, 3 * SECOND));
    EXPECT_EQ(episode.count(), 1U);
    EXPECT_EQ(episode.first_wall_ns(), 3 * SECOND);
    EXPECT_EQ(episode.due_ns(), 3 * PERIOD);
}

TEST(FailingEpisode, TheDueTimeSaturates) {
    FailingEpisode episode(PERIOD);
    constexpr std::int64_t LATE = std::numeric_limits<std::int64_t>::max() - 1;
    EXPECT_TRUE(episode.failed("EIO", "a", LATE, 0));
    EXPECT_EQ(episode.due_ns(), std::numeric_limits<std::int64_t>::max());
    EXPECT_FALSE(episode.warning_due(LATE));
}

// scada-tagd's episode (D-327): the first WARNING at once, then a period
// apart; the first monotonic time kept for the record's DOWN_S.
TEST(FailingEpisode, WithNoFirstDelayTheWarningIsDueAtOnce) {
    FailingEpisode episode(PERIOD, 0);
    EXPECT_TRUE(episode.failed("down", "", 5, SECOND));
    EXPECT_EQ(episode.first_ns(), 5);
    EXPECT_EQ(episode.due_ns(), 5);
    EXPECT_TRUE(episode.warning_due(5));
    EXPECT_FALSE(episode.warning_due(5 + PERIOD - 1));
    EXPECT_TRUE(episode.warning_due(5 + PERIOD));
    EXPECT_TRUE(episode.end());
    EXPECT_EQ(episode.first_ns(), 0);
}

// An episode that begins again within a period of the last WARNING waits
// for the period; one that begins later warns at once (D-327).
TEST(FailingEpisode, ANewEpisodeWarnsNoSoonerThanAPeriodAfterTheLast) {
    FailingEpisode episode(PERIOD, 0);
    EXPECT_TRUE(episode.failed("down", "", 0, 0));
    EXPECT_TRUE(episode.warning_due(0));
    EXPECT_TRUE(episode.end());
    EXPECT_TRUE(episode.failed("down", "", 10, 0));
    EXPECT_EQ(episode.due_ns(), PERIOD);
    EXPECT_FALSE(episode.warning_due(PERIOD - 1));
    EXPECT_FALSE(episode.end());  // no WARNING in it: its end is silent
    EXPECT_TRUE(episode.failed("down", "", PERIOD + 1, 0));
    EXPECT_EQ(episode.due_ns(), PERIOD + 1);
    EXPECT_TRUE(episode.warning_due(PERIOD + 1));
}

// A load's episode keeps D-320's timing across episodes: a period after
// each first failure, whatever the last WARNING was.
TEST(FailingEpisode, ALoadEpisodeKeepsItsDelayAfterAnEarlierWarning) {
    FailingEpisode episode(PERIOD);
    EXPECT_TRUE(episode.failed("EIO", "a", 0, 0));
    EXPECT_TRUE(episode.warning_due(PERIOD));
    EXPECT_TRUE(episode.end());
    EXPECT_TRUE(episode.failed("EIO", "a", PERIOD + 1, 0));
    EXPECT_EQ(episode.due_ns(), 2 * PERIOD + 1);
}

TEST(FailingEpisode, TheFirstDelayIsClampedToThePeriod) {
    FailingEpisode longer(PERIOD, 2 * PERIOD);
    EXPECT_TRUE(longer.failed("down", "", 0, 0));
    EXPECT_EQ(longer.due_ns(), PERIOD);
    FailingEpisode negative(PERIOD, -1);
    EXPECT_TRUE(negative.failed("down", "", 7, 0));
    EXPECT_EQ(negative.due_ns(), 7);
}

std::string text_of(const std::array<char, UTC_TEXT_SIZE>& text) {
    return {text.data(), text.size()};
}

TEST(StartWait, TheUtcTextHasSecondsAndAZ) {
    EXPECT_EQ(text_of(utc_text(0)), "1970-01-01T00:00:00Z");
    // 2026-12-21T14:58:02Z, with a fraction that is truncated.
    constexpr std::int64_t MOMENT = 1'797'865'082;
    EXPECT_EQ(text_of(utc_text(MOMENT * SECOND + SECOND - 1)),
              "2026-12-21T14:58:02Z");
    // 2000-02-29T23:59:59Z, a leap day.
    EXPECT_EQ(text_of(utc_text(951'868'799 * SECOND)), "2000-02-29T23:59:59Z");
    // Before the epoch: floored, not rounded towards zero.
    EXPECT_EQ(text_of(utc_text(-1)), "1969-12-31T23:59:59Z");
    EXPECT_EQ(text_of(utc_text(std::numeric_limits<std::int64_t>::max())),
              "2262-04-11T23:47:16Z");
}

}  // namespace
}  // namespace scada::driver::detail
