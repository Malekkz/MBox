#include "scada/confctl/locks.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/child.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <chrono>
#include <string>

namespace scada::confctl {

Result<confchild::HostLock> take_host_lock_under(
    const confstore::Store& store, const confstore::StoreLock& held,
    const std::string& path, std::chrono::milliseconds wait) {
    if (const Status status = confstore::check_held(store, held);
        !status.ok()) {
        return status;
    }
    return confchild::take_host_lock(path, wait);
}

}  // namespace scada::confctl
