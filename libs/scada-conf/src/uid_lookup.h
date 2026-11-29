#ifndef SCADA_CONF_SRC_UID_LOOKUP_H
#define SCADA_CONF_SRC_UID_LOOKUP_H

// How `SystemUidLookup` reads an error of `getpwnam_r` (decision D-152).

#include "scada/common/status.h"

#include <cstdint>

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

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_UID_LOOKUP_H
