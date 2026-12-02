// A commit of a version a validation left in `versions/<n>.tmp`
// (`commit_prepared`), stopped after each of its calls, as a power cut or
// a kill stops it, and what the next start finds (configuration schemas
// 13.4, 13.5; the review of slice 102d; decision D-210). Its own test, as
// each sweep is, so that each stays well within the unit tests' time limit
// under emulation. The model and its limits are in power_cut_support.h.

#include "power_cut_support.h"

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace scada::confcommit::power_cut {
namespace {

// Version 1 committed and applied in a store at `root`, then version 2
// prepared as a validation leaves it, and its commit made with `ops`.
void prepared_commit(const fs::path& root, CrashingOps& ops) {
    const OpenStore before(root, "before");
    ASSERT_TRUE(before.ok());
    prepare(before.store(), before.lock());
    test_support::write_prepared(root / "versions", 2, 1,
                                 sample_request(HASH_B));
    static_cast<void>(commit_prepared(before.store(), before.lock(),
                                      test_support::prepared_of(2), owner(),
                                      ops));
}

// The calls a whole prepared commit makes.
std::size_t prepared_commit_steps() {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-count-");
    if (!temp.has_value()) {
        ADD_FAILURE() << "no temporary directory";
        return 0;
    }
    CrashingOps ops;
    prepared_commit(temp.value().path(), ops);
    return ops.steps();
}

// The prepared commit stopped after `steps` calls, then the next start's
// recovery: `active` names a whole version, and back on the old one the
// store takes the next commit.
void expect_whole_after_prepared_cut(std::size_t steps) {
    SCOPED_TRACE("stopped after " + std::to_string(steps) + " steps");
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confcommit-cut-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const fs::path root = temp.value().path();
    CrashingOps ops(steps);
    prepared_commit(root, ops);
    const OpenStore next(root, "--recover");
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(recover(next.store(), next.lock(), NOW_MS, owner()).ok());
    if (expect_whole(next.store(), root) == 1) {
        EXPECT_TRUE(
            commit(next.store(), next.lock(), sample_request(HASH_B), owner())
                .ok());
    }
}

// A commit of a version a validation left in `versions/2.tmp`, stopped
// after each of its calls, then the next start's recovery: `active` names a
// whole version, the old or the new, and nothing is left over.
TEST(PowerCut, EveryStepOfAPreparedCommitLeavesAWholeStore) {
    const std::size_t total = prepared_commit_steps();
    ASSERT_GT(total, 0U);
    for (std::size_t steps = 0; steps <= total; ++steps) {
        expect_whole_after_prepared_cut(steps);
    }
}

}  // namespace
}  // namespace scada::confcommit::power_cut
