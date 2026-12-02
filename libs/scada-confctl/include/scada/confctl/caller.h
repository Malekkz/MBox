#ifndef SCADA_CONFCTL_CALLER_H
#define SCADA_CONFCTL_CALLER_H

// Who may change the configuration (configuration schemas 13; owner decision
// 1 on #102): root only, and nothing taken from the environment. Check C-1
// of the review of 102d: it comes first, before any path is opened or the
// store touched. Decision D-208.

#include "scada/common/status.h"

#include <sys/types.h>

namespace scada::confctl {

// What the process runs as, read from the kernel, never from the
// environment (no SUDO_USER or the like).
struct Credentials {
    uid_t real_uid = 0;
    uid_t effective_uid = 0;
    // getauxval(AT_SECURE): the program was started set-user-id,
    // set-group-id or with file capabilities, so its caller is someone
    // else.
    bool secure = false;
};

// The calling process's credentials: getuid, geteuid, getauxval(AT_SECURE).
[[nodiscard]] Credentials process_credentials() noexcept;

// C-1: OK only if the real and the effective uid are both 0 and AT_SECURE
// is 0. Otherwise FAILED_PRECONDITION "scadactl config must run as root,
// not set-user-id".
[[nodiscard]] Status require_root(const Credentials& credentials) noexcept;

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_CALLER_H
