#ifndef SCADA_CONFSTORE_SRC_STATUS_OF_H
#define SCADA_CONFSTORE_SRC_STATUS_OF_H

// The status a failed open or read of the version store gives, from its
// errno. Internal to the library; tested on its own so that no errno moves
// between a failure that passes and one that does not without a test
// failing (#437, D-292).

#include "scada/common/static_string.h"
#include "scada/common/status.h"

namespace scada::confstore::detail {

// ENOENT is NOT_FOUND; EACCES and EPERM are PERMISSION_DENIED; ENOMEM,
// EMFILE and ENFILE are RESOURCE_EXHAUSTED; a store that cannot be reached
// as configured (ELOOP, ENAMETOOLONG, ENOTDIR, ENXIO, ENODEV) is
// FAILED_PRECONDITION; EIO and any other errno is IO_ERROR. `what` is the
// message.
[[nodiscard]] Status status_of(int error, StaticString what) noexcept;

}  // namespace scada::confstore::detail

#endif  // SCADA_CONFSTORE_SRC_STATUS_OF_H
