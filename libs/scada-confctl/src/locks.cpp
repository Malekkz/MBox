#include "scada/confctl/locks.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confchild/child.h"
#include "scada/confstore/lock.h"

#include <chrono>
#include <string>

namespace scada::confctl {

Result<confchild::HostLock> take_host_lock_under(
    const confstore::StoreLock& held, const std::string& path,
    std::chrono::milliseconds wait) {
    if (held.descriptor() < 0) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the host lock is taken only with the store lock held");
    }
    return confchild::take_host_lock(path, wait);
}

}  // namespace scada::confctl
