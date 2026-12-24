// The block-read merging factor of phase 2's acceptance (reference 18.2;
// issue #108, slice 108-c; decision D-340), on the framework's planner: the
// requests of one poll group of evenly spaced single-register points are
// exactly `merged_requests` of `scada/test/block_merging.h`, computed from
// the keys by the planner's documented rule (driver interface contract
// 6.3), over a grid of request sizes, point counts and gaps; and a range
// inside a gap is never bridged, of any kind (CS A.4: a bridged gap
// touches no range). The process test on the real driver and simulator
// checks the same counts on the wire (ModbusMerging, D-340).

#include "scada/common/status.h"
#include "scada/driver/plan.h"
#include "scada/test/block_merging.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

namespace scada::driver {
namespace {

using Kind = ReadRange::Kind;
using scada::test::merged_requests;

// The largest Modbus request in registers (CS A.4), and the sizes the
// grid tries: the smallest, both parities, and the largest, odd, the case
// the committee names.
constexpr std::uint64_t MAX_REGISTERS = 125;
constexpr std::array<std::uint64_t, 5> SIZES{1, 2, 3, MAX_REGISTERS - 1,
                                             MAX_REGISTERS};
// Every count up to SMALL_COUNTS, and each count next to a request's
// boundary for the first BOUNDARIES requests: where the formula could be
// off by one.
constexpr std::uint64_t SMALL_COUNTS = 20;
constexpr std::uint64_t BOUNDARIES = 3;

// `count` single-unit points of one poll group, `spacing` units apart from
// address `first`, each its own cluster.
std::vector<PlanPoint> spaced(std::uint64_t count, std::uint64_t spacing,
                              std::uint64_t first = 0) {
    std::vector<PlanPoint> points;
    points.reserve(count);
    for (std::uint64_t index = 0; index < count; ++index) {
        const auto point = static_cast<std::uint32_t>(index);
        points.push_back(PlanPoint{.point = point,
                                   .poll_group = 0,
                                   .cluster = point,
                                   .space = 0,
                                   .unit_id = 1,
                                   .first = first + (index * spacing),
                                   .count = 1});
    }
    return points;
}

// The counts the grid tries for `per_request` points a request.
std::vector<std::uint64_t> counts_for(std::uint64_t per_request) {
    std::vector<std::uint64_t> counts;
    for (std::uint64_t count = 1; count <= SMALL_COUNTS; ++count) {
        counts.push_back(count);
    }
    for (std::uint64_t request = 1; request <= BOUNDARIES; ++request) {
        const std::uint64_t edge = request * per_request;
        counts.insert(counts.end(), {edge - 1, edge, edge + 1});
    }
    return counts;
}

// The requests of the poll group, or none if the planner refused.
std::uint64_t requests_of(const std::vector<PlanPoint>& points,
                          const ReadRules& rules) {
    ReadPlan plan;
    const Status status = plan_blocks(points, rules, 1, plan);
    EXPECT_TRUE(status.ok()) << status.message();
    return status.ok() && !plan.by_group.empty() ? plan.by_group[0].size() : 0;
}

// Every count of `counts_for` with `max_units`, `spacing` and `max_gap`
// takes exactly `merged_requests` requests.
::testing::AssertionResult grid_case(std::uint64_t max_units,
                                     std::uint64_t spacing,
                                     std::uint64_t max_gap) {
    const ReadRules rules{.max_units = max_units, .max_gap = max_gap};
    const std::uint64_t per_request = ((max_units - 1) / spacing) + 1;
    for (const std::uint64_t count : counts_for(per_request)) {
        const std::uint64_t planned =
            requests_of(spaced(count, spacing), rules);
        const std::uint64_t expected =
            merged_requests(count, spacing, max_units, max_gap);
        if (count != 0 && planned != expected) {
            return ::testing::AssertionFailure()
                   << count << " points " << spacing << " apart, max_units "
                   << max_units << ", max_gap " << max_gap << ": " << planned
                   << " requests, the rule gives " << expected;
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(PlanMerging, EvenlySpacedPointsTakeTheFormulasRequests) {
    for (const std::uint64_t max_units : SIZES) {
        for (const std::uint64_t spacing : {1U, 2U, 3U}) {
            EXPECT_TRUE(grid_case(max_units, spacing, 0));
            EXPECT_TRUE(grid_case(max_units, spacing, 1));
        }
    }
}

// The committee's case: 2 apart, max_gap 1, an odd max_registers (125):
// ceil(N / floor((R + 1) / 2)), not ceil((2N - 1) / R).
TEST(PlanMerging, TheOddLargestRequestHolds63PointsTwoApart) {
    constexpr std::uint64_t PER_REQUEST = (MAX_REGISTERS + 1) / 2;
    const ReadRules rules{.max_units = MAX_REGISTERS, .max_gap = 1};
    EXPECT_EQ(requests_of(spaced(PER_REQUEST, 2), rules), 1U);
    EXPECT_EQ(requests_of(spaced(PER_REQUEST + 1, 2), rules), 2U);
    EXPECT_EQ(merged_requests(PER_REQUEST + 1, 2, MAX_REGISTERS, 1), 2U);
    // The other reading would make 63 points 125 registers, one request,
    // and 64 points 127, two: it agrees here, so a count where it does not
    // shows which rule the planner keeps. With 126 points the two readings
    // give 2 (the planner's) and 3.
    constexpr std::uint64_t POINTS = 2 * PER_REQUEST;
    EXPECT_EQ(requests_of(spaced(POINTS, 2), rules), 2U);
    EXPECT_NE((2 * POINTS - 1 + MAX_REGISTERS - 1) / MAX_REGISTERS, 2U);
}

// 10 points 2 apart, 0 to 18, with a range of `kind` on the gap at 9: two
// requests, the one below ending at 8 and the one above starting at 10.
constexpr std::uint64_t RANGE_POINTS = 10;
constexpr std::uint64_t IN_GAP = 9;

::testing::AssertionResult split_at(Kind kind) {
    ReadRules rules{.max_units = MAX_REGISTERS, .max_gap = 1};
    rules.ranges = {ReadRange{.kind = kind,
                              .space = 0,
                              .unit_id = 1,
                              .first = IN_GAP,
                              .last = IN_GAP}};
    ReadPlan plan;
    if (!plan_blocks(spaced(RANGE_POINTS, 2), rules, 1, plan).ok() ||
        plan.by_group.size() != 1 || plan.by_group[0].size() != 2) {
        return ::testing::AssertionFailure()
               << "kind " << static_cast<int>(kind) << ": not two requests";
    }
    const Request& low = plan.requests[plan.by_group[0][0]];
    const Request& high = plan.requests[plan.by_group[0][1]];
    if (low.first + low.count - 1 != IN_GAP - 1 || high.first != IN_GAP + 1) {
        return ::testing::AssertionFailure()
               << "kind " << static_cast<int>(kind) << ": requests at "
               << low.first << "+" << low.count << " and " << high.first;
    }
    return ::testing::AssertionSuccess();
}

// A range of any kind inside a gap is never bridged, though `max_gap`
// would allow the gap (CS A.4; `bridgeable`): the points on each side are
// read by requests of their own.
TEST(PlanMerging, ARangeInsideAGapIsNeverBridged) {
    ASSERT_EQ(requests_of(spaced(RANGE_POINTS, 2),
                          ReadRules{.max_units = MAX_REGISTERS, .max_gap = 1}),
              1U);
    for (const Kind kind :
         {Kind::NO_READ, Kind::ATOMIC, Kind::EXCLUSIVE, Kind::SIDE_EFFECT}) {
        EXPECT_TRUE(split_at(kind));
    }
}

}  // namespace
}  // namespace scada::driver
