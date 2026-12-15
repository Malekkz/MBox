#ifndef SCADA_TEST_SKIP_H
#define SCADA_TEST_SKIP_H

// Test support: skipping a whole test program, so that CTest can tell a
// skip from a pass and a failure.
//
// CTest reads a test as skipped when its program ends with SKIP_EXIT_STATUS
// (the test property SKIP_RETURN_CODE 77). SKIP_REGULAR_EXPRESSION is not
// used: it wins over the exit status, so a program with one skipped and one
// failed test would be reported as skipped (issue #431). A program
// therefore checks its precondition once, before any test runs, and ends
// with SKIP_EXIT_STATUS when it does not hold; every other outcome is its
// tests' own.

#include <string_view>

namespace scada::test {

// The exit status CTest takes as "skipped" (SKIP_RETURN_CODE 77).
inline constexpr int SKIP_EXIT_STATUS = 77;

// If `skip`, no test of this program has started yet and no failure is on
// record (not in a test, a global environment or an earlier suite's
// SetUpTestSuite), writes `why` to standard error and ends the program with
// SKIP_EXIT_STATUS. Otherwise (only when the whole program is run by hand:
// CTest runs a skippable suite on its own), ending would discard a result,
// so it skips the calling suite with GTEST_SKIP and `why` instead: the
// program still fails if anything failed. If not `skip`, returns. Called
// from SetUpTestSuite.
void skip_program_if(bool skip, std::string_view why);

}  // namespace scada::test

#endif
