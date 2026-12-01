// The drop of configuration schemas 13.1 with real users, as conformance
// test 22 asks: run as root (`sudo ctest --preset root`), the child's real,
// effective and saved uid and gid are the check user's and not 0, it has no
// supplementary group and no capability, it cannot raise RLIMIT_DATA or
// become root again, and its parent-death signal is set. The check user
// here is nobody (65534); the lookup of `scada-check` itself is tested with
// a fake database in check_user_test.cpp.

#include "child_testing.h"
#include "probe_support.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"

#include <gtest/gtest.h>

#include <grp.h>
#include <linux/capability.h>
#include <linux/prctl.h>
#include <linux/securebits.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <filesystem>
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

// The step of a child run with `faults` that refused it, or NONE if it
// ran.
SetupStep refused_at(const testing::Faults& faults) {
    const Result<ChildOutcome> outcome =
        testing::run_child_with_faults(probe({"report"}), NOBODY, faults);
    if (!outcome.ok()) {
        ADD_FAILURE() << outcome.status().message();
        return SetupStep::NONE;
    }
    EXPECT_TRUE(outcome.value().output.empty());
    return outcome.value().ending == Ending::NOT_STARTED ? outcome.value().step
                                                         : SetupStep::NONE;
}

// Each step of the drop that is skipped is caught by the verification
// before exec (13.1 step 6).
TEST_F(ChildRoot, ASkippedStepIsCaughtByItsCheck) {
    EXPECT_EQ(refused_at({.skip_groups = true}), SetupStep::VERIFY_GROUPS);
    EXPECT_EQ(refused_at({.skip_gid = true}), SetupStep::VERIFY_GIDS);
    EXPECT_EQ(refused_at({.skip_uid = true}), SetupStep::VERIFY_UIDS);
    // Real and effective uid changed, the saved one kept.
    EXPECT_EQ(refused_at({.keep_saved_uid = true}), SetupStep::VERIFY_UIDS);
}

// Capabilities kept across the change of uid (secure bits) and an ambient
// set: each check stands alone behind the one before it.
TEST_F(ChildRoot, EachCapabilityCheckStandsAlone) {
    const auto bits =
        static_cast<unsigned long>(issecure_mask(SECURE_NO_SETUID_FIXUP) |
                                   issecure_mask(SECURE_KEEP_CAPS));
    // An ambient capability needs it in the inheritable set too.
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> caps{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    ASSERT_EQ(::syscall(SYS_capget, &header, caps.data()), 0);
    const std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> saved =
        caps;
    caps[0].inheritable |= 1U << CAP_NET_BIND_SERVICE;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    ASSERT_EQ(::syscall(SYS_capset, &header, caps.data()), 0);
    // prctl has no other form.
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    ASSERT_EQ(::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE,
                      CAP_NET_BIND_SERVICE, 0, 0),
              0);
    ASSERT_EQ(::prctl(PR_SET_SECUREBITS, bits, 0, 0, 0), 0);
    const SetupStep sets = refused_at({});
    const SetupStep ambient = refused_at({.skip_capability_sets = true});
    const SetupStep setuid_probe =
        refused_at({.skip_capability_sets = true, .skip_ambient = true});
    ::prctl(PR_SET_SECUREBITS, 0UL, 0, 0, 0);
    ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    ::syscall(SYS_capset, &header, saved.data());
    EXPECT_EQ(sets, SetupStep::VERIFY_CAPABILITIES);
    EXPECT_EQ(ambient, SetupStep::VERIFY_AMBIENT);
    EXPECT_EQ(setuid_probe, SetupStep::VERIFY_SETUID);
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

// The fallback directory of a test build's lock, made beforehand by another
// user, is refused, and the reason names it and its owner (the review of
// #245).
TEST(ChildRootLock, AFallbackLockDirectoryOfAnotherUserIsRefused) {
    namespace fs = std::filesystem;
    const fs::path base =
        fs::temp_directory_path() /
        ("scada-confchild-owner-" + std::to_string(::getpid()));
    const fs::path dir = base / ("scada-check-" + std::to_string(::geteuid()));
    fs::create_directories(dir);
    fs::permissions(dir, fs::perms::owner_all);
    ASSERT_EQ(::chown(dir.c_str(), test::NOBODY_UID, test::NOBODY_GID), 0);
    {
        const std::string base_text = base.string();
        const test::EnvironmentGuard tmp("TMPDIR", base_text.c_str());
        const test::EnvironmentGuard xdg("XDG_RUNTIME_DIR", nullptr);
        std::string reason;
        EXPECT_EQ(test_build_lock_file(&reason).status().code(),
                  StatusCode::FAILED_PRECONDITION);
        EXPECT_EQ(reason, dir.string() + " belongs to uid 65534, not 0");
    }
    fs::remove_all(base);
}

}  // namespace
}  // namespace scada::confchild
