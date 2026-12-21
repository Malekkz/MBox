// The criterion for SCADA_E_BUSY that conformance tests 26 and 27 share
// (decisions D-57, D-318), and how test 27 judges one call of
// scada_tag_read_many (#384).

#include "scada/test/busy_rate.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using scada::test::busy_bound;
using scada::test::busy_per_million;
using scada::test::busy_rate_gates;
using scada::test::busy_run_fails;
using scada::test::busy_text;
using scada::test::busy_within_bound;
using scada::test::CallLedger;
using scada::test::code_name;
using scada::test::failure_text;
using scada::test::judge_read_many;
using scada::test::poisson_quantile;
using scada::test::ReadManyTally;
using scada::test::tally_read_many;

// A call of conformance test 27: 500 items, 20,000 calls of them.
constexpr std::size_t BATCH = 500;
constexpr std::uint64_t CALLS = 20'000;
constexpr std::uint64_t READS = BATCH * CALLS;
// The item that gave SCADA_E_BUSY twice on main at 8929eedd (#384).
constexpr std::size_t ITEM_135 = 135;

std::vector<int> all_ok() {
    return std::vector<int>(BATCH, SCADA_OK);
}

// The bound for 20 million reads that test 26's comment names, and the one
// for test 27's 10 million item reads.
TEST(BusyRate, TheBoundIsThePoissonQuantileOfTheCriterion) {
    constexpr double TWENTY = 20.0;
    constexpr double TEN = 10.0;
    EXPECT_EQ(poisson_quantile(TWENTY, scada::test::BUSY_QUANTILE), 35U);
    EXPECT_EQ(poisson_quantile(TEN, scada::test::BUSY_QUANTILE), 21U);
    EXPECT_EQ(poisson_quantile(0.0, scada::test::BUSY_QUANTILE), 0U);
    // P(X <= 18) for a mean of 8.3056 is 0.999 - 9e-9: the quantile is 19,
    // and a comparison loosened by 1e-4 would give 18.
    constexpr double NEAR_THE_CUT = 8.3056;
    EXPECT_EQ(poisson_quantile(NEAR_THE_CUT, scada::test::BUSY_QUANTILE), 19U);
    EXPECT_EQ(busy_bound(READS), 21U);
    // The bound counts reads, not calls: 20,000 calls would give 1.
    EXPECT_EQ(busy_bound(CALLS), 1U);
}

TEST(BusyRate, TheRateIsPerMillionReads) {
    constexpr double TWO_IN_TEN_MILLION = 0.2;
    EXPECT_DOUBLE_EQ(busy_per_million(2, READS), TWO_IN_TEN_MILLION);
    EXPECT_DOUBLE_EQ(busy_per_million(0, 0), 0.0);
}

TEST(BusyRate, AllOkIsNeitherBusyNorOther) {
    const ReadManyTally tally = tally_read_many(SCADA_OK, all_ok());
    EXPECT_EQ(tally.busy, 0U);
    EXPECT_FALSE(tally.other);
}

// The recurrence on main at 8929eedd: the call returned SCADA_E_BUSY and
// item 135 was busy. One busy read, no failure; twice in a run is 2, below
// the bound of 21.
TEST(BusyRate, TheRecurrenceAt8929eeddIsCountedNotFailed) {
    std::vector<int> status = all_ok();
    status[ITEM_135] = SCADA_E_BUSY;
    std::uint64_t busy = 0;
    for (int call = 0; call < 2; ++call) {
        const ReadManyTally tally = tally_read_many(SCADA_E_BUSY, status);
        EXPECT_EQ(tally.busy, 1U);
        EXPECT_FALSE(tally.other);
        busy += tally.busy;
    }
    EXPECT_LE(busy, busy_bound(READS));
}

// Every busy item counts, not only the first.
TEST(BusyRate, EachBusyItemCounts) {
    std::vector<int> status = all_ok();
    status[1] = SCADA_E_BUSY;
    status[ITEM_135] = SCADA_E_BUSY;
    status[BATCH - 1] = SCADA_E_BUSY;
    const ReadManyTally tally = tally_read_many(SCADA_E_BUSY, status);
    EXPECT_EQ(tally.busy, 3U);
    EXPECT_FALSE(tally.other);
}

// Any other item code fails the test at once, beside busy items or not.
TEST(BusyRate, AnyOtherItemCodeIsAFailure) {
    std::vector<int> status = all_ok();
    status[ITEM_135] = SCADA_E_TYPE;
    EXPECT_TRUE(tally_read_many(SCADA_E_TYPE, status).other);

    status[0] = SCADA_E_BUSY;
    status[ITEM_135] = SCADA_E_INVALID;
    const ReadManyTally both = tally_read_many(SCADA_E_BUSY, status);
    EXPECT_TRUE(both.other);
    EXPECT_EQ(both.busy, 1U);
}

// The call's code must agree with its items: SCADA_OK for all OK, else the
// code of the first item that was not read.
TEST(BusyRate, ACallCodeThatDisagreesWithItsItemsIsAFailure) {
    EXPECT_TRUE(tally_read_many(SCADA_E_BUSY, all_ok()).other);
    EXPECT_TRUE(tally_read_many(SCADA_E_INVALID, all_ok()).other);

    std::vector<int> status = all_ok();
    status[ITEM_135] = SCADA_E_BUSY;
    EXPECT_TRUE(tally_read_many(SCADA_OK, status).other);
    EXPECT_TRUE(tally_read_many(SCADA_E_INVALID, status).other);
}

// A run passes at the bound and fails one above it.
TEST(BusyRate, ARunPassesAtTheBoundAndFailsAboveIt) {
    const std::uint64_t bound = busy_bound(READS);
    EXPECT_TRUE(busy_within_bound(0, READS));
    EXPECT_TRUE(busy_within_bound(bound, READS));
    EXPECT_FALSE(busy_within_bound(bound + 1, READS));
}

// The gate is CTest's SCADA_TAG_BUSY_GATE: "1" gates, anything else or
// nothing reports only.
TEST(BusyRate, OnlyAGateOfOneGates) {
    constexpr const char* GATE = "SCADA_TAG_BUSY_GATE";
    // NOLINTBEGIN(concurrency-mt-unsafe): this test program runs one thread
    ASSERT_EQ(::setenv(GATE, "1", 1), 0);
    EXPECT_TRUE(busy_rate_gates());
    ASSERT_EQ(::setenv(GATE, "0", 1), 0);
    EXPECT_FALSE(busy_rate_gates());
    ASSERT_EQ(::setenv(GATE, "", 1), 0);
    EXPECT_FALSE(busy_rate_gates());
    ASSERT_EQ(::unsetenv(GATE), 0);
    EXPECT_FALSE(busy_rate_gates());
    // NOLINTEND(concurrency-mt-unsafe)
}

// The name of the call of test 27 that gave SCADA_E_BUSY at item 135 on
// main at 8929eedd.
constexpr const char* CALL_9602 = "read_many_500 call 9602";

// The recurrence at 8929eedd, judged as test 27 judges it: counted and
// named, not a failure; two such calls are within the bound.
TEST(BusyRate, TheLedgerCountsTheRecurrenceAndDoesNotFail) {
    CallLedger ledger;
    std::vector<int> status = all_ok();
    status[ITEM_135] = SCADA_E_BUSY;
    EXPECT_FALSE(judge_read_many(ledger, CALL_9602, SCADA_E_BUSY, status));
    EXPECT_FALSE(judge_read_many(ledger, "read_many_500 call 9702",
                                 SCADA_E_BUSY, status));
    EXPECT_EQ(ledger.failed, 0U);
    EXPECT_TRUE(ledger.lines.empty());
    EXPECT_EQ(ledger.busy, 2U);
    EXPECT_EQ(ledger.reads, 2 * BATCH);
    ASSERT_EQ(ledger.busy_lines.size(), 2U);
    EXPECT_EQ(ledger.busy_lines[0],
              "read_many_500 call 9602 item 135: SCADA_E_BUSY (14)");
    EXPECT_FALSE(busy_run_fails(ledger.busy, READS, true));
}

// Every call is judged, whatever it returned: reads count by item, and an
// OK call with a non-OK item disagrees with its items and fails.
TEST(BusyRate, TheLedgerJudgesEveryCallItemByItem) {
    CallLedger ledger;
    EXPECT_FALSE(judge_read_many(ledger, "call 0", SCADA_OK, all_ok()));
    EXPECT_EQ(ledger.reads, BATCH);
    EXPECT_EQ(ledger.failed, 0U);

    std::vector<int> busy = all_ok();
    busy[ITEM_135] = SCADA_E_BUSY;
    EXPECT_TRUE(judge_read_many(ledger, "call 1", SCADA_OK, busy));
    EXPECT_EQ(ledger.busy, 1U);
    EXPECT_EQ(ledger.failed, 1U);

    std::vector<int> type = all_ok();
    type[ITEM_135] = SCADA_E_TYPE;
    EXPECT_TRUE(judge_read_many(ledger, "call 2", SCADA_OK, type));
    EXPECT_EQ(ledger.failed, 2U);
    EXPECT_EQ(ledger.reads, 3 * BATCH);
    EXPECT_EQ(ledger.lines.size(), 4U);
}

// A failed call is counted and named with each item that was not read.
TEST(BusyRate, TheLedgerNamesAFailedCallAndItsItems) {
    CallLedger ledger;
    std::vector<int> status = all_ok();
    status[ITEM_135] = SCADA_E_TYPE;
    EXPECT_TRUE(judge_read_many(ledger, CALL_9602, SCADA_E_TYPE, status));
    EXPECT_EQ(ledger.failed, 1U);
    EXPECT_EQ(ledger.busy, 0U);
    EXPECT_EQ(failure_text(ledger),
              "1 calls failed: a code other than SCADA_OK, or one their "
              "items disagree with\n"
              "  read_many_500 call 9602: SCADA_E_TYPE (5)\n"
              "  read_many_500 call 9602 item 135: SCADA_E_TYPE (5)");

    scada::test::note_failed_call(ledger, "write call 7", SCADA_E_NOT_OWNER);
    EXPECT_EQ(ledger.failed, 2U);
    EXPECT_EQ(ledger.lines.back(), "write call 7: SCADA_E_NOT_OWNER (4)");
}

// The names stop at MAX_NAMED; the counts do not.
TEST(BusyRate, TheLedgerNamesAtMostMaxNamed) {
    CallLedger ledger;
    const std::vector<int> busy(BATCH, SCADA_E_BUSY);
    EXPECT_FALSE(judge_read_many(ledger, "call 0", SCADA_E_BUSY, busy));
    EXPECT_EQ(ledger.busy, BATCH);
    EXPECT_EQ(ledger.busy_lines.size(), scada::test::MAX_NAMED);
    EXPECT_EQ(busy_text(ledger, 0).substr(0, 37),
              "500 SCADA_E_BUSY in 500 reads; bound ");
}

// The run fails only where the build gates, and only above the bound.
TEST(BusyRate, ARunFailsOnlyWhereGatedAndAboveTheBound) {
    const std::uint64_t bound = busy_bound(READS);
    EXPECT_FALSE(busy_run_fails(bound, READS, true));
    EXPECT_TRUE(busy_run_fails(bound + 1, READS, true));
    EXPECT_FALSE(busy_run_fails(bound + 1, READS, false));
    EXPECT_FALSE(busy_run_fails(READS, READS, false));
}

TEST(BusyRate, CodesAreNamed) {
    EXPECT_EQ(code_name(SCADA_OK), "SCADA_OK (0)");
    EXPECT_EQ(code_name(SCADA_E_BUSY), "SCADA_E_BUSY (14)");
    constexpr int NOT_A_CODE = 99;
    EXPECT_EQ(code_name(NOT_A_CODE), "unknown (99)");
    EXPECT_EQ(code_name(-1), "unknown (-1)");
}

}  // namespace
