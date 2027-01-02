// Core dumps of a limited child (see core_dump.h).

#include "scada/common/core_dump.h"

#include "scada/common/status.h"

#include <linux/prctl.h>
#include <sys/prctl.h>

namespace scada {

Status forbid_core_dump() noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        return {StatusCode::IO_ERROR,
                "the process could not be made non-dumpable"};
    }
    return {};
}

}  // namespace scada
