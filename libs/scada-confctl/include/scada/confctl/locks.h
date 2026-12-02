#ifndef SCADA_CONFCTL_LOCKS_H
#define SCADA_CONFCTL_LOCKS_H

// The order of the two locks (D-208): the store lock (13.2), then the host
// lock of the children (13.1), always. A command takes the host lock only
// through this function, which needs the store lock held, so the order
// cannot be reversed by mistake; an offline validation, which has no store,
// takes the host lock alone.

#include "scada/common/result.h"
#include "scada/confchild/child.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <chrono>
#include <string>

namespace scada::confctl {

// confchild::take_host_lock, with `held`, the lock of `store`, held:
// FAILED_PRECONDITION if `held` is not `store`'s (confstore::check_held).
[[nodiscard]] Result<confchild::HostLock> take_host_lock_under(
    const confstore::Store& store, const confstore::StoreLock& held,
    const std::string& path, std::chrono::milliseconds wait);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_LOCKS_H
