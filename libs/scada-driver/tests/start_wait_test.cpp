// How a driver started from the version store waits (the review of 8a-3,
// Q1, B1): the back-off and the meaning of each attach result.

#include "../src/start_wait.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>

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

}  // namespace
}  // namespace scada::driver::detail
