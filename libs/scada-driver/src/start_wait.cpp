// How a driver waits at its start (see start_wait.h).

#include "start_wait.h"

#include "scada/common/log.h"
#include "scada/common/status.h"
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

LogLevel retained_log_level(const scada_retain_status_t& status) noexcept {
    return status.final_waits_expired > 0 || status.files_rejected > 0 ||
                   status.directory_unusable > 0 ||
                   status.ambiguous_restores > 0
               ? LogLevel::WARNING
               : LogLevel::INFO;
}

bool reload_failure_passes(const Status& status) noexcept {
    return status.code() == StatusCode::RESOURCE_EXHAUSTED;
}

HoldVerdict hold_verdict(const Status& store, const Status& file,
                         bool same_config_id) noexcept {
    if (!store.ok()) {
        // The owner's ruling Q14 on #301, narrowing 10A: as the load's
        // passing(), only an I/O error or exhaustion passes; a store denied,
        // missing or not a directory is a deployment fault a retry does
        // not mend.
        const bool passes = store.code() == StatusCode::IO_ERROR ||
                            store.code() == StatusCode::RESOURCE_EXHAUSTED;
        return {.held = false,
                .passes = passes,
                .reason = passes ? "the store cannot be opened"
                                 : "the store cannot be opened, and a retry "
                                   "will not open it"};
    }
    if (!file.ok()) {
        if (file.code() == StatusCode::RESOURCE_EXHAUSTED) {
            // Memory or a descriptor; the message is a literal.
            return {.held = false, .passes = true, .reason = file.message()};
        }
        if (file.code() == StatusCode::IO_ERROR) {
            // The owner's ruling 12A on #301: as the load's I/O errors.
            return {.held = false,
                    .passes = true,
                    .reason =
                        "the running configuration's file cannot be "
                        "read now"};
        }
        return {.held = false,
                .passes = false,
                .reason = "the running configuration cannot be held"};
    }
    if (!same_config_id) {
        return {.held = false,
                .passes = false,
                .reason =
                    "the running configuration's file is of another "
                    "config_id"};
    }
    return {.held = true, .passes = false, .reason = {}};
}

}  // namespace scada::driver::detail
