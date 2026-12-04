// How a driver waits at its start (see start_wait.h).

#include "start_wait.h"

#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>

namespace scada::driver::detail {

std::int64_t next_backoff_ns(std::int64_t current_ns) noexcept {
    if (current_ns >= MAX_BACKOFF_NS / 2) {
        return MAX_BACKOFF_NS;
    }
    return std::clamp<std::int64_t>(current_ns * 2, FIRST_BACKOFF_NS,
                                    MAX_BACKOFF_NS);
}

AttachVerdict attach_verdict(int code, int error_number) noexcept {
    switch (code) {
        case SCADA_OK:
            return AttachVerdict::ATTACHED;
        case SCADA_E_NOT_FOUND:
            return AttachVerdict::IDLE;
        case SCADA_E_RETIRING:
        // SCADA_E_TAGD_DOWN is a guard: attach never returns it today (TD
        // 11.2 lists its codes). A stopped scada-tagd's generation stays
        // attachable (TD 10.1), and only `scada_tag_status` reports it down
        // (#281).
        case SCADA_E_TAGD_DOWN:
            return AttachVerdict::WAIT;
        case SCADA_E_IO:
            // ENOENT: no base directory or no `current`; EAGAIN: the
            // generation is not running yet (TD 11.2).
            return error_number == ENOENT || error_number == EAGAIN
                       ? AttachVerdict::WAIT
                       : AttachVerdict::FAULT;
        default:
            return AttachVerdict::FAULT;
    }
}

}  // namespace scada::driver::detail
