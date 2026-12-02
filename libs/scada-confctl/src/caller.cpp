#include "scada/confctl/caller.h"

#include "scada/common/status.h"

#include <elf.h>  // AT_SECURE
#include <sys/auxv.h>
#include <unistd.h>

namespace scada::confctl {

Credentials process_credentials() noexcept {
    return Credentials{.real_uid = ::getuid(),
                       .effective_uid = ::geteuid(),
                       .secure = ::getauxval(AT_SECURE) != 0};
}

Status require_root(const Credentials& credentials) noexcept {
    if (credentials.real_uid != 0 || credentials.effective_uid != 0 ||
        credentials.secure) {
        return {StatusCode::FAILED_PRECONDITION,
                "scadactl config must run as root, not set-user-id"};
    }
    return {};
}

}  // namespace scada::confctl
