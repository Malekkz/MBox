#ifndef SCADA_DRIVER_SRC_START_WAIT_H
#define SCADA_DRIVER_SRC_START_WAIT_H

// How a driver started from the version store waits (the review of 8a-3,
// Q1, Q2, B1; D-142 as amended by 8a-3b): for the tag database with a
// back-off, and, idle or refused, for a change of `active` or `current`
// with a poll.

#include "scada/common/log.h"
#include "scada/tag/scada_tag.h"

#include <cstdint>

namespace scada::driver::detail {

// The back-off of the wait for the tag database: 1 s, doubled after each
// attempt that found it not ready, at most 10 s.
inline constexpr std::int64_t FIRST_BACKOFF_NS = 1'000'000'000;
inline constexpr std::int64_t MAX_BACKOFF_NS = 10'000'000'000;

// The wait after one of `current_ns`: twice it, within FIRST_BACKOFF_NS
// and MAX_BACKOFF_NS.
[[nodiscard]] std::int64_t next_backoff_ns(std::int64_t current_ns) noexcept;

// The poll of `active` and `current` while idle, refused or running (Q2).
inline constexpr std::int64_t POLL_PERIOD_NS = 5'000'000'000;

// What the result of an attach means for the start.
enum class AttachVerdict : std::uint8_t {
    ATTACHED = 1,
    // No base directory, no `current`, a generation not running yet, or
    // one retiring with no new one: wait with the back-off and try again.
    WAIT,
    // The process is not in the generation's process table: it has no
    // channel in this generation (CS 13.7). Idle, and try again at the
    // poll.
    IDLE,
    // Anything else (a wrong user, a mode, a second process of the name, a
    // header of another layout): a fault; the start fails.
    FAULT,
};

// The verdict on `code`, a result of `scada_tag_attach_opts`, with
// `error_number` the errno it left for SCADA_E_IO.
[[nodiscard]] AttachVerdict attach_verdict(int code, int error_number) noexcept;

// The level of the `driver-retained` record after an attach (D-266):
// WARNING when a FINAL wait ran out, a retain file was rejected, the
// retain directory could not be used, or a value was restored where no
// file was provably later than every other (D-279), since values may then
// be older or missing; INFO otherwise.
[[nodiscard]] LogLevel retained_log_level(
    const scada_retain_status_t& status) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_START_WAIT_H
