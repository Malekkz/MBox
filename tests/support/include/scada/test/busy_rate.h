#ifndef SCADA_TEST_BUSY_RATE_H
#define SCADA_TEST_BUSY_RATE_H

// Test support: the criterion of tag database contract section 16 for the
// read retry limit, fewer than 1 SCADA_E_BUSY in 1,000,000 reads, as
// conformance tests 26 and 27 judge it (decisions D-57, D-318).
//
// A run is judged statistically: it fails when its count of SCADA_E_BUSY
// is above the BUSY_QUANTILE quantile of a Poisson count whose mean is
// what a rate of exactly the criterion gives over the run's reads. A
// change that doubles the rate fails most of the time; code at the
// criterion fails about once in a thousand runs.

#include <cstdint>
#include <span>

namespace scada::test {

// The criterion: fewer than 1 SCADA_E_BUSY in this many reads.
inline constexpr double READS_PER_ALLOWED_BUSY = 1'000'000.0;

// A run fails when its count of SCADA_E_BUSY is above this quantile.
inline constexpr double BUSY_QUANTILE = 0.999;

// The smallest count k with P(X <= k) >= `quantile` for X Poisson with mean
// `mean`, `mean` at least 0 and `quantile` in (0, 1).
[[nodiscard]] std::uint64_t poisson_quantile(double mean, double quantile);

// The most SCADA_E_BUSY a run of `reads` reads may have and pass: the
// BUSY_QUANTILE quantile for a mean of `reads` / READS_PER_ALLOWED_BUSY.
[[nodiscard]] std::uint64_t busy_bound(std::uint64_t reads);

// True if a run with `busy` SCADA_E_BUSY in `reads` reads passes: `busy` is
// at most busy_bound(`reads`).
[[nodiscard]] bool busy_within_bound(std::uint64_t busy, std::uint64_t reads);

// `busy` in `reads`, per READS_PER_ALLOWED_BUSY reads; 0 reads count as 1.
[[nodiscard]] double busy_per_million(std::uint64_t busy, std::uint64_t reads);

// True if CTest says that this build gates on the criterion: the
// environment variable SCADA_TAG_BUSY_GATE is "1", which tests/CMakeLists.txt
// sets for an optimised build without a sanitizer (decision D-57). Other
// builds report the count only.
[[nodiscard]] bool busy_rate_gates();

// One call of scada_tag_read_many as conformance test 27 judges it
// (decision D-318): `busy` items gave SCADA_E_BUSY, which the criterion
// counts; `other` is true if anything else went wrong, which fails the test
// at once.
struct ReadManyTally {
    std::uint64_t busy = 0;
    bool other = false;
};

// Judges a call that returned `code` with the item codes `status`. Only
// SCADA_OK and SCADA_E_BUSY items are accepted; the call must return
// SCADA_OK when every item is SCADA_OK, and SCADA_E_BUSY when the first
// item that is not is SCADA_E_BUSY (contract section 13: `read_many`
// returns the code of the first tag that was not read).
[[nodiscard]] ReadManyTally tally_read_many(int code,
                                            std::span<const int> status);

}  // namespace scada::test

#endif
