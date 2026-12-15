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

}  // namespace

void skip_program_if(bool skip, std::string_view why) {
    if (!skip) {
        return;
    }
    if (any_test_started()) {
        // Called from SetUpTestSuite, this skips every test of the suite;
        // the results of the tests that ran are kept.
        GTEST_SKIP() << why;
    }
    const std::string text(why);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): the one way to write to stderr before _Exit
    static_cast<void>(std::fprintf(stderr, "skipped: %s\n", text.c_str()));
    static_cast<void>(std::fflush(stdout));
    std::_Exit(SKIP_EXIT_STATUS);
}

}  // namespace scada::test
