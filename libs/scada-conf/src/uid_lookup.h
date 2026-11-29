#ifndef SCADA_CONF_SRC_UID_LOOKUP_H
#define SCADA_CONF_SRC_UID_LOOKUP_H

// How `SystemUidLookup` asks the user database and reads its errors
// (decision D-161), with the calls of the C library replaceable, so that a
// test can give each answer.

#include "scada/common/result.h"
#include "scada/common/status.h"

#include <pwd.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace scada::conf {

// What one error of `getpwnam_r` means.
enum class LookupAnswer : std::uint8_t {
    NO_SUCH_USER,  // ENOENT, ESRCH, EBADF, EPERM: the user is not there
    GROW,          // ERANGE: a larger buffer is needed
    FAILED,        // any other: the lookup failed
};

// The meaning of `error`, an error number `getpwnam_r` returned (not 0).
[[nodiscard]] LookupAnswer lookup_answer(int error) noexcept;

// The status of a failed lookup with `error`: RESOURCE_EXHAUSTED for
// ENOMEM, EMFILE and ENFILE, IO_ERROR otherwise.
[[nodiscard]] Status lookup_failure(int error);

// The buffer of `getpwnam_r` when the C library gives no size, and the most
// it grows to on ERANGE.
inline constexpr std::size_t DEFAULT_BUFFER_BYTES = std::size_t{16} * 1024;
inline constexpr std::size_t MAX_BUFFER_BYTES = std::size_t{1024} * 1024;

// The calls a lookup makes.
struct UserDatabase {
    // As `getpwnam_r`: 0 with `*found` the entry or nullptr, or an error
    // number.
    std::function<int(const char* name, passwd* entry, char* buffer,
                      std::size_t size, passwd** found)>
        get_by_name;
    // As `sysconf(_SC_GETPW_R_SIZE_MAX)`: a size, or -1 for none.
    std::function<long()> buffer_size;
};

// The C library's calls.
[[nodiscard]] UserDatabase system_user_database();

// The first buffer for a size `sysconf` gave: 16 KiB for none (0 or
// below), at most 1 MiB.
[[nodiscard]] std::size_t first_buffer_size(long size) noexcept;

// The uid of `user` in `database`, as `UidLookup::uid_of` says: nothing for
// no such user; an error for a failed lookup, and RESOURCE_EXHAUSTED when
// its entry does not fit 1 MiB. The buffer doubles on ERANGE, never past
// 1 MiB.
[[nodiscard]] Result<std::optional<std::uint32_t>> look_up_uid(
    const UserDatabase& database, std::string_view user);

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_UID_LOOKUP_H
