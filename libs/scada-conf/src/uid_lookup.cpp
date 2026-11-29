// The uid lookups of stage 6 (configuration schemas contract 12.2;
// decision D-152).

#include "uid_lookup.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/tag_set.h"

#include <pwd.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

namespace {

// The buffer of `getpwnam_r` when the C library gives no size, and the most
// it grows to on ERANGE.
constexpr std::size_t DEFAULT_BUFFER_BYTES = std::size_t{16} * 1024;
constexpr std::size_t MAX_BUFFER_BYTES = std::size_t{1024} * 1024;

[[nodiscard]] std::size_t first_buffer_size() {
    const long size = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    if (size <= 0) {
        return DEFAULT_BUFFER_BYTES;
    }
    const auto bytes = static_cast<unsigned long>(size);
    return bytes > MAX_BUFFER_BYTES ? MAX_BUFFER_BYTES
                                    : static_cast<std::size_t>(bytes);
}

}  // namespace

LookupAnswer lookup_answer(int error) noexcept {
    // The errors `getpwnam_r` may give for a name it does not know (its
    // manual page, NOTES).
    if (error == ENOENT || error == ESRCH || error == EBADF || error == EPERM) {
        return LookupAnswer::NO_SUCH_USER;
    }
    return error == ERANGE ? LookupAnswer::GROW : LookupAnswer::FAILED;
}

Status lookup_failure(int error) {
    if (error == ENOMEM || error == EMFILE || error == ENFILE) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "cannot read the user database");
    }
    return Status(StatusCode::IO_ERROR, "cannot read the user database");
}

Result<std::optional<std::uint32_t>> SystemUidLookup::uid_of(
    std::string_view user) const {
    const std::string name(user);
    std::vector<char> buffer(first_buffer_size());
    for (;;) {
        passwd entry{};
        passwd* found = nullptr;
        const int error = ::getpwnam_r(name.c_str(), &entry, buffer.data(),
                                       buffer.size(), &found);
        if (error != 0) {
            switch (lookup_answer(error)) {
                case LookupAnswer::NO_SUCH_USER:
                    return std::optional<std::uint32_t>();
                case LookupAnswer::GROW:
                    if (buffer.size() >= MAX_BUFFER_BYTES) {
                        return Status(StatusCode::RESOURCE_EXHAUSTED,
                                      "a user's entry is larger than 1 MiB");
                    }
                    buffer.resize(buffer.size() * 2);
                    continue;
                case LookupAnswer::FAILED:
                    break;
            }
            return lookup_failure(error);
        }
        if (found == nullptr) {
            return std::optional<std::uint32_t>();
        }
        return std::optional<std::uint32_t>(
            static_cast<std::uint32_t>(entry.pw_uid));
    }
}

Result<std::optional<std::uint32_t>> FixedUidLookup::uid_of(
    std::string_view user) const {
    const auto found = users_.find(user);
    if (found == users_.end()) {
        return std::optional<std::uint32_t>();
    }
    return std::optional<std::uint32_t>(found->second);
}

}  // namespace scada::conf
