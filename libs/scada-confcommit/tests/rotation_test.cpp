// A commit whose `started` entry rotates the history, stopped after each of
// its calls, and what the next start finds (configuration schemas 13.2,
// 13.4; decision D-196). The history rotates at SMALL_HISTORY_BYTES here.

#include "power_cut_support.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>
#include <vector>

namespace scada::confcommit::power_cut {
namespace {

TEST(PowerCut, EveryStepOfACommitThatRotatesTheHistoryLeavesAWholeStore) {
    const std::vector<std::size_t> cuts = commit_cuts(true);
    ASSERT_FALSE(cuts.empty());
    for (const std::size_t steps : cuts) {
        expect_whole_after_cut(steps, true);
    }
}

}  // namespace
}  // namespace scada::confcommit::power_cut
