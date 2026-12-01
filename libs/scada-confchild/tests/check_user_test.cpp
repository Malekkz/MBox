// The lookup of `scada-check` before the fork and the choice of a test build
// (configuration schemas 13.1).

#include "scada/confchild/check_user.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <sys/types.h>
#include <unistd.h>

#include <optional>
#include <string>
#include <string_view>

namespace scada::confchild {
namespace {

constexpr uid_t CHECK_UID = 990;
constexpr gid_t CHECK_GID = 990;
constexpr gid_t SCADA_GID = 980;

// What the fake database holds.
struct Entries {
    std::optional<ChildUser> check_user =
        ChildUser{.uid = CHECK_UID, .gid = CHECK_GID};
    std::optional<gid_t> scada_group = SCADA_GID;
    bool users_fail = false;
    bool groups_fail = false;
};

// A database with at most the check user and the group scada.
class FakeDirectory final : public UserDirectory {
public:
    explicit FakeDirectory(Entries entries = {}) : entries_(entries) {}

    [[nodiscard]] Result<std::optional<ChildUser>> user(
        std::string_view name) const override {
        if (entries_.users_fail) {
            return Status(StatusCode::IO_ERROR, "no database");
        }
        return name == CHECK_USER ? entries_.check_user : std::nullopt;
    }
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view name) const override {
        if (entries_.groups_fail) {
            return Status(StatusCode::IO_ERROR, "no database");
        }
        return name == SCADA_GROUP ? entries_.scada_group : std::nullopt;
    }

private:
    Entries entries_;
};

TEST(CheckUser, TheCheckUserIsFound) {
    const FakeDirectory directory;
    std::string reason;
    const Result<ChildUser> user = look_up_check_user(directory, reason);
    ASSERT_TRUE(user.ok()) << reason;
    EXPECT_EQ(user.value().uid, CHECK_UID);
    EXPECT_EQ(user.value().gid, CHECK_GID);
    EXPECT_TRUE(reason.empty());
}

TEST(CheckUser, WithoutAGroupScadaTheUserIsFound) {
    const FakeDirectory directory(Entries{.scada_group = std::nullopt});
    std::string reason;
    EXPECT_TRUE(look_up_check_user(directory, reason).ok()) << reason;
}

// Each case of 13.1 refuses, and names its cause.
TEST(CheckUser, ARefusedUserIsAFailedPrecondition) {
    struct Case {
        std::optional<ChildUser> user;
        std::string_view reason;
    };
    for (const Case& refused : {
             Case{.user = std::nullopt, .reason = "does not exist"},
             Case{.user = ChildUser{.uid = 0, .gid = CHECK_GID},
                  .reason = "uid 0"},
             Case{.user = ChildUser{.uid = CHECK_UID, .gid = 0},
                  .reason = "gid 0"},
             Case{.user = ChildUser{.uid = CHECK_UID, .gid = SCADA_GID},
                  .reason = "the gid of the group scada"},
         }) {
        const FakeDirectory directory(Entries{.check_user = refused.user});
        std::string reason;
        const Result<ChildUser> user = look_up_check_user(directory, reason);
        EXPECT_EQ(user.status().code(), StatusCode::FAILED_PRECONDITION)
            << refused.reason;
        EXPECT_NE(reason.find(refused.reason), std::string::npos) << reason;
    }
}

TEST(CheckUser, ADatabaseThatCannotBeReadIsItsOwnError) {
    for (const bool users : {true, false}) {
        const FakeDirectory directory(
            Entries{.users_fail = users, .groups_fail = !users});
        std::string reason;
        const Result<ChildUser> user = look_up_check_user(directory, reason);
        EXPECT_EQ(user.status().code(), StatusCode::IO_ERROR);
        EXPECT_FALSE(reason.empty());
    }
}

// Only an unprivileged caller skips the change of uid (13.1, "A test
// build").
TEST(CheckUser, OnlyAnUnprivilegedCallerIsATestBuild) {
    constexpr uid_t USER = 1000;
    const CallerCredentials ordinary{
        .real_uid = USER, .effective_uid = USER, .saved_uid = USER};
    EXPECT_EQ(drop_for(ordinary), Drop::CALLER_TEST_BUILD);
    CallerCredentials caller = ordinary;
    caller.real_uid = 0;
    EXPECT_EQ(drop_for(caller), Drop::TO_CHECK_USER);
    caller = ordinary;
    caller.effective_uid = 0;
    EXPECT_EQ(drop_for(caller), Drop::TO_CHECK_USER);
    caller = ordinary;
    caller.any_permitted_capability = true;
    EXPECT_EQ(drop_for(caller), Drop::TO_CHECK_USER);
    EXPECT_EQ(drop_for(CallerCredentials{}), Drop::TO_CHECK_USER);
}

TEST(CheckUser, TheCallersCredentialsAreRead) {
    const Result<CallerCredentials> caller = caller_credentials();
    ASSERT_TRUE(caller.ok());
    EXPECT_EQ(caller.value().effective_uid, ::geteuid());
    EXPECT_EQ(caller.value().real_gid, ::getgid());
}

}  // namespace
}  // namespace scada::confchild
