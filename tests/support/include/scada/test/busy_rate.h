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

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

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

// True if a run with `busy` SCADA_E_BUSY in `reads` reads fails: only where
// the build gates (`gates`, busy_rate_gates()), and only above
// busy_bound(`reads`).
[[nodiscard]] bool busy_run_fails(std::uint64_t busy, std::uint64_t reads,
                                  bool gates);

// At most this many failed calls and items, and as many busy items, are
// named; the counts are exact.
inline constexpr std::size_t MAX_NAMED = 20;

// The name of the tag library's return code `code`, and the code, as
// "SCADA_E_BUSY (14)"; "unknown (code)" for a code the library has not.
[[nodiscard]] std::string code_name(int code);

// The calls of conformance test 27 that fail it and the items of its
// `read_many` calls (#384, decision D-318). `failed` counts the calls that
// fail the test and `lines` names the first MAX_NAMED of them and of their
// items. `reads` counts the items of `read_many` judged, `busy` those that
// gave SCADA_E_BUSY, and `busy_lines` names the first MAX_NAMED of them.
struct CallLedger {
    std::size_t failed = 0;
    std::vector<std::string> lines;
    std::uint64_t reads = 0;
    std::uint64_t busy = 0;
    std::vector<std::string> busy_lines;
};

// Records that the call named `what` gave `code` and fails the test.
void note_failed_call(CallLedger& ledger, const std::string& what, int code);

// Judges one call of scada_tag_read_many, named `what`, that returned `code`
// with the item codes `status`, whatever `code` is: its items are added to
// `reads`, its busy items to `busy` and named in `busy_lines`. Returns true
// if the call fails the test (tally_read_many's `other`); it is then
// counted in `failed` and named in `lines`, with each item that was not
// read.
bool judge_read_many(CallLedger& ledger, const std::string& what, int code,
                     std::span<const int> status);

// The message of the calls that fail the test: the count and the names. A
// call of `read_many` may fail with SCADA_OK, when its items disagree.
[[nodiscard]] std::string failure_text(const CallLedger& ledger);

// The message of a count of SCADA_E_BUSY above `bound`: the count, the
// reads, the bound and the named busy items.
[[nodiscard]] std::string busy_text(const CallLedger& ledger,
                                    std::uint64_t bound);

}  // namespace scada::test

#endif
