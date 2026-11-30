#ifndef SCADA_CONFCHILD_CHECK_USER_H
#define SCADA_CONFCHILD_CHECK_USER_H

// Who a child of `scada-conf` runs as (configuration schemas 13.1, ruling C-3
// as amended): the unprivileged system user `scada-check`, looked up before
// the fork and refused if it could reach what it must not; or, in a test
// build whose caller is unprivileged, the caller itself.

#include "scada/common/result.h"

#include <sys/types.h>

#include <optional>
#include <string>
#include <string_view>

namespace scada::confchild {

// The name of the check user and of the group it must not have (13.1).
inline constexpr std::string_view CHECK_USER = "scada-check";
inline constexpr std::string_view SCADA_GROUP = "scada";

// The uid and primary gid a child runs as.
struct ChildUser {
    uid_t uid = 0;
    gid_t gid = 0;
};

// The user and group database, for the lookup before the fork. A test gives
// its own.
class UserDirectory {
public:
    UserDirectory() = default;
    virtual ~UserDirectory() = default;
    UserDirectory(const UserDirectory&) = delete;
    UserDirectory& operator=(const UserDirectory&) = delete;
    UserDirectory(UserDirectory&&) = delete;
    UserDirectory& operator=(UserDirectory&&) = delete;

    // The uid and primary gid of the user `name`: nullopt if there is none,
    // an error if the database could not be read.
    [[nodiscard]] virtual Result<std::optional<ChildUser>> user(
        std::string_view name) const = 0;
    // The gid of the group `name`, the same way.
    [[nodiscard]] virtual Result<std::optional<gid_t>> group(
        std::string_view name) const = 0;
};

// The system's database (getpwnam_r, getgrnam_r).
class SystemUserDirectory final : public UserDirectory {
public:
    [[nodiscard]] Result<std::optional<ChildUser>> user(
        std::string_view name) const override;
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view name) const override;
};

// `scada-check` from `directory` (13.1, before the fork). Refused, with
// FAILED_PRECONDITION and `reason` set, if the user does not exist, if its
// uid or gid is 0, or if its gid is that of `scada`; a database that cannot
// be read is its own error, with `reason` set too. The caller reports a
// refusal as CF-1012, and runs no child.
[[nodiscard]] Result<ChildUser> look_up_check_user(
    const UserDirectory& directory, std::string& reason);

// What the calling process holds, for the choice of a test build.
struct CallerCredentials {
    uid_t real_uid = 0;
    uid_t effective_uid = 0;
    uid_t saved_uid = 0;
    gid_t real_gid = 0;
    gid_t effective_gid = 0;
    gid_t saved_gid = 0;
    // True if the permitted capability set is not empty.
    bool any_permitted_capability = false;
};

// The credentials of the calling thread (getresuid, getresgid, capget).
[[nodiscard]] Result<CallerCredentials> caller_credentials();

// How a child gets its user.
enum class Drop : unsigned char {
    // setgroups, setgid and setuid to the check user (13.1 step 3).
    TO_CHECK_USER,
    // A test build: the caller is unprivileged, the change of uid is
    // skipped, and the child is verified to be the caller (13.1, "A test
    // build"). The caller of `run_child` logs that it chose this.
    CALLER_TEST_BUILD,
};

// The test build is chosen only by the caller's own credentials: its real
// and effective uid are both other than 0 and its permitted capability set
// is empty. Anything else drops, and fails closed if it cannot; no build
// setting or option changes this.
[[nodiscard]] Drop drop_for(const CallerCredentials& caller) noexcept;

}  // namespace scada::confchild

#endif  // SCADA_CONFCHILD_CHECK_USER_H
