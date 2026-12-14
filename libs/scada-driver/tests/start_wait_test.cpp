// How a driver started from the version store waits (the review of 8a-3,
// Q1, B1): the back-off and the meaning of each attach result.

#include "../src/start_wait.h"

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/driver/load.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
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

}  // namespace
}  // namespace scada::driver::detail
