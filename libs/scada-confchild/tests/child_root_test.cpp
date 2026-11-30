// The drop of configuration schemas 13.1 with real users, as conformance
// test 22 asks: run as root (`sudo ctest --preset root`), the child's real,
// effective and saved uid and gid are the check user's and not 0, it has no
// supplementary group and no capability, it cannot raise RLIMIT_DATA or
// become root again, and its parent-death signal is set. The check user
// here is nobody (65534); the lookup of `scada-check` itself is tested with
// a fake database in check_user_test.cpp.

#include "probe_support.h"
#include "scada/common/result.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <gtest/gtest.h>

#include <grp.h>
#include <linux/prctl.h>
#include <linux/securebits.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <map>
#include <string>

namespace scada::confchild {
namespace {

using test::NOBODY_GID;
using test::NOBODY_UID;
using test::probe;
using test::report_of;

constexpr ChildTarget NOBODY{.drop = Drop::TO_CHECK_USER,
                             .user = {.uid = NOBODY_UID, .gid = NOBODY_GID}};

class ChildRoot : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
        // The caller holds supplementary groups, which the child must drop.
        const std::array<gid_t, 2> groups{1, 2};
        ASSERT_EQ(::setgroups(groups.size(), groups.data()), 0);
    }
    void TearDown() override { ::setgroups(0, nullptr); }
};

TEST_F(ChildRoot, TheChildIsTheCheckUserAndNothingMore) {
    const Result<ChildOutcome> outcome = run_child(probe({"report"}), NOBODY);
    ASSERT_TRUE(outcome.ok());
    ASSERT_EQ(outcome.value().ending, Ending::EXITED)
        << to_string(outcome.value().step);
    const std::map<std::string, std::string> report =
        report_of(outcome.value().output);
    EXPECT_EQ(report.at("uids"), "65534:65534:65534");
    EXPECT_EQ(report.at("gids"), "65534:65534:65534");
    EXPECT_EQ(report.at("groups"), "0");
    EXPECT_EQ(report.at("capabilities"), "0:0:0");
    // NOLINTNEXTLINE(misc-include-cleaner): from <csignal>, which the check does not map
    EXPECT_EQ(report.at("death"), std::to_string(SIGKILL));
    EXPECT_EQ(report.at("nnp"), "1");
    EXPECT_EQ(report.at("raise_data"), "refused");
    EXPECT_EQ(report.at("setuid0"), "refused");
}

// A root caller always drops: the choice of a test build sees it.
TEST_F(ChildRoot, ARootCallerIsNeverATestBuild) {
    const Result<CallerCredentials> caller = caller_credentials();
    ASSERT_TRUE(caller.ok());
    EXPECT_EQ(drop_for(caller.value()), Drop::TO_CHECK_USER);
}

// The verification fails closed on a target that the lookup would refuse:
// gid 0, uid 0.
TEST_F(ChildRoot, ATargetWithUidOrGidZeroNeverRuns) {
    for (const ChildUser user : {ChildUser{.uid = NOBODY_UID, .gid = 0},
                                 ChildUser{.uid = 0, .gid = NOBODY_GID}}) {
        const Result<ChildOutcome> outcome = run_child(
            probe({"report"}), {.drop = Drop::TO_CHECK_USER, .user = user});
        ASSERT_TRUE(outcome.ok());
        EXPECT_EQ(outcome.value().ending, Ending::NOT_STARTED);
        EXPECT_TRUE(outcome.value().step == SetupStep::VERIFY_UIDS ||
                    outcome.value().step == SetupStep::VERIFY_GIDS)
            << to_string(outcome.value().step);
        EXPECT_TRUE(outcome.value().output.empty());
    }
}

// Secure bits can keep capabilities across the change of uid (13.1 step
// 6): a caller with SECBIT_NO_SETUID_FIXUP gives a child that keeps them,
// and the verification refuses it before exec.
TEST_F(ChildRoot, CapabilitiesKeptBySecureBitsAreRefused) {
    const auto bits =
        static_cast<unsigned long>(issecure_mask(SECURE_NO_SETUID_FIXUP) |
                                   issecure_mask(SECURE_KEEP_CAPS));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    ASSERT_EQ(::prctl(PR_SET_SECUREBITS, bits, 0, 0, 0), 0);
    const Result<ChildOutcome> outcome = run_child(probe({"report"}), NOBODY);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    ASSERT_EQ(::prctl(PR_SET_SECUREBITS, 0UL, 0, 0, 0), 0);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.value().step, SetupStep::VERIFY_CAPABILITIES);
    EXPECT_TRUE(outcome.value().output.empty());
}

// A root caller that asks for a test build is refused by the verification:
// it would run as root.
TEST_F(ChildRoot, ARootTestBuildNeverRuns) {
    const Result<ChildOutcome> outcome = run_child(
        probe({"report"}),
        {.drop = Drop::CALLER_TEST_BUILD, .user = {.uid = 0, .gid = 0}});
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value().ending, Ending::NOT_STARTED);
    EXPECT_EQ(outcome.value().step, SetupStep::VERIFY_UIDS);
}

}  // namespace
}  // namespace scada::confchild
