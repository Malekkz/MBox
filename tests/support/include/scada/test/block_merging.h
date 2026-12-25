#ifndef SCADA_TEST_BLOCK_MERGING_H
#define SCADA_TEST_BLOCK_MERGING_H

// Test support: how many requests the framework's block planner makes for
// one poll group of evenly spaced points (issue #108, slice 108-c;
// decision D-340), from its documented rule (driver interface contract
// 6.3; `plan_blocks` in scada/driver/plan.h): it joins the points of one
// poll group in address order, each request as large as `max_units`
// allows, and bridges a gap between two points only when the gap is at
// most `max_gap` units and touches no range. The tests of the merging
// factor compute their expected counts here, from the keys, and never
// write them down (the committee's ruling on #108, "Merging (PR c)").

#include <cstdint>

namespace scada::test {

// The requests of one poll group that reads `points` single-unit points,
// the first at some address and each next one `spacing` units further
// (`spacing` >= 1), within `max_units` units a request and `max_gap`
// bridged units, no range among them. Points `spacing` apart leave
// `spacing` - 1 units between them: bridged when that is at most
// `max_gap`; then a request of k points spans 1 + (k - 1) x `spacing`
// units, so it holds floor((`max_units` - 1) / `spacing`) + 1 points. For
// `spacing` 2 that is floor((`max_units` + 1) / 2), the committee's
// ceil(N / floor((max_registers + 1) / 2)).
[[nodiscard]] constexpr std::uint64_t merged_requests(std::uint64_t points,
                                                      std::uint64_t spacing,
                                                      std::uint64_t max_units,
                                                      std::uint64_t max_gap) {
    if (points == 0) {
        return 0;
    }
    if (spacing == 0 || max_units == 0) {
        return points;  // outside the rule's form: one request each
    }
    const std::uint64_t gap = spacing - 1;
    if (gap > max_gap) {
        return points;
    }
    const std::uint64_t per_request = ((max_units - 1) / spacing) + 1;
    return (points + per_request - 1) / per_request;
}

}  // namespace scada::test

#endif  // SCADA_TEST_BLOCK_MERGING_H
