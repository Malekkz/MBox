#include "scada/confchild/check_user.h"

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <grp.h>
#include <linux/capability.h>
#include <pwd.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confchild {
namespace {

// The buffer of getpwnam_r and getgrnam_r starts at this size and doubles
// on ERANGE up to the last; a group with more members than fit is a
// database this does not read.
constexpr std::size_t FIRST_BUFFER = 1024;
constexpr std::size_t LAST_BUFFER = std::size_t{1} << 20U;

// Calls `lookup(buffer)` with a growing buffer until it does not report
// ERANGE; returns its result, or ERANGE past the last size.
template <typename Lookup>
int with_buffer(const Lookup& lookup) {
    for (std::size_t size = FIRST_BUFFER; size <= LAST_BUFFER; size *= 2) {
        std::vector<char> buffer(size);
        const int result = lookup(buffer);
        if (result != ERANGE) {
            return result;
        }
    }
    return ERANGE;
}

}  // namespace

Result<std::optional<ChildUser>> SystemUserDirectory::user(
    std::string_view name) const {
    try {
        const std::string text(name);
        passwd entry{};
        passwd* found = nullptr;
        const int result = with_buffer([&](std::vector<char>& buffer) {
            return ::getpwnam_r(text.c_str(), &entry, buffer.data(),
                                buffer.size(), &found);
        });
        if (result != 0) {
            return Status(StatusCode::IO_ERROR,
                          "the user database could not be read");
        }
        if (found == nullptr) {
            return std::optional<ChildUser>{};
        }
        return std::optional<ChildUser>{
            ChildUser{.uid = entry.pw_uid, .gid = entry.pw_gid}};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to read the user database");
    }
}

Result<std::optional<gid_t>> SystemUserDirectory::group(
    std::string_view name) const {
    try {
        const std::string text(name);
        ::group entry{};
        ::group* found = nullptr;
        const int result = with_buffer([&](std::vector<char>& buffer) {
            return ::getgrnam_r(text.c_str(), &entry, buffer.data(),
                                buffer.size(), &found);
        });
        if (result != 0) {
            return Status(StatusCode::IO_ERROR,
                          "the group database could not be read");
        }
        if (found == nullptr) {
            return std::optional<gid_t>{};
        }
        return std::optional<gid_t>{entry.gr_gid};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to read the group database");
    }
}

Result<ChildUser> look_up_check_user(const UserDirectory& directory,
                                     std::string& reason) {
    const Result<std::optional<ChildUser>> user = directory.user(CHECK_USER);
    if (!user.ok()) {
        reason = "the user scada-check could not be looked up";
        return user.status();
    }
    const Result<std::optional<gid_t>> scada = directory.group(SCADA_GROUP);
    if (!scada.ok()) {
        reason = "the group scada could not be looked up";
        return scada.status();
    }
    const Status refused(StatusCode::FAILED_PRECONDITION,
                         "the check user is refused");
    const std::optional<ChildUser>& entry = user.value();
    if (!entry.has_value()) {
        reason = "the user scada-check does not exist";
        return refused;
    }
    const ChildUser found = entry.value();
    if (found.uid == 0) {
        reason = "the user scada-check has uid 0";
        return refused;
    }
    if (found.gid == 0) {
        reason = "the user scada-check has gid 0";
        return refused;
    }
    const std::optional<gid_t>& scada_gid = scada.value();
    if (scada_gid.has_value() && scada_gid.value() == found.gid) {
        reason = "the user scada-check has the gid of the group scada";
        return refused;
    }
    return found;
}

Result<CallerCredentials> caller_credentials() {
    CallerCredentials caller;
    if (::getresuid(&caller.real_uid, &caller.effective_uid,
                    &caller.saved_uid) != 0 ||
        ::getresgid(&caller.real_gid, &caller.effective_gid,
                    &caller.saved_gid) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the credentials of the caller could not be read");
    }
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> data{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the capabilities of the caller could not be read");
    }
    for (const __user_cap_data_struct& word : data) {
        if (word.permitted != 0) {
            caller.any_permitted_capability = true;
        }
    }
    return caller;
}

Drop drop_for(const CallerCredentials& caller) noexcept {
    const bool unprivileged = caller.real_uid != 0 &&
                              caller.effective_uid != 0 &&
                              !caller.any_permitted_capability;
    return unprivileged ? Drop::CALLER_TEST_BUILD : Drop::TO_CHECK_USER;
}

}  // namespace scada::confchild
