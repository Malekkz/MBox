#include "scada/test/skip.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace scada::test {
namespace {

// Whether a test of this program has started. A test that has not run yet
// counts as passed in gtest's totals, so its start time is what tells.
bool any_test_started() {
    const ::testing::UnitTest& tests = *::testing::UnitTest::GetInstance();
    for (int suite_index = 0; suite_index < tests.total_test_suite_count();
         ++suite_index) {
        const ::testing::TestSuite& suite = *tests.GetTestSuite(suite_index);
        for (int test_index = 0; test_index < suite.total_test_count();
             ++test_index) {
            if (suite.GetTestInfo(test_index)->result()->start_timestamp() !=
                0) {
                return true;
            }
        }
    }
    return false;
}

// Whether a failure is on record that no test result holds: a failing
// global environment (the unit test's ad hoc result) or a failing
// SetUpTestSuite of an earlier suite (that suite's ad hoc result). gtest
// then skips those tests without starting them, so no start time shows it.
bool any_failure_recorded() {
    const ::testing::UnitTest& tests = *::testing::UnitTest::GetInstance();
    if (tests.Failed() || tests.ad_hoc_test_result().Failed()) {
        return true;
    }
    for (int suite_index = 0; suite_index < tests.total_test_suite_count();
         ++suite_index) {
        if (tests.GetTestSuite(suite_index)->ad_hoc_test_result().Failed()) {
            return true;
        }
    }
    return false;
}

}  // namespace

void skip_program_if(bool skip, std::string_view why) {
    if (!skip) {
        return;
    }
    if (any_test_started() || any_failure_recorded()) {
        // Called from SetUpTestSuite, this skips every test of the suite;
        // the results of the tests that ran, and any failure on record,
        // are kept, so the program still exits 1 after a failure.
        GTEST_SKIP() << why;
    }
    const std::string text(why);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): the one way to write to stderr before _Exit
    static_cast<void>(std::fprintf(stderr, "skipped: %s\n", text.c_str()));
    static_cast<void>(std::fflush(stdout));
    std::_Exit(SKIP_EXIT_STATUS);
}

}  // namespace scada::test
