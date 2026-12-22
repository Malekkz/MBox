#ifndef SCADA_DRIVER_SRC_START_WAIT_H
#define SCADA_DRIVER_SRC_START_WAIT_H

// How a driver started from the version store waits (the review of 8a-3,
// Q1, Q2, B1; D-142 as amended by 8a-3b): for the tag database with a
// back-off, and, idle or refused, for a change of `active` or `current`
// with a poll.

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/tag/scada_tag.h"

#include <array>
#include <cstdint>
#include <new>
#include <optional>
#include <string>
#include <string_view>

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

// How often the main thread asks the tag library whether scada-tagd is
// down (D-327, #502): at the heartbeat wake, at most once in this time.
inline constexpr std::int64_t TAGD_LOOK_PERIOD_NS = 1'000'000'000;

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

// Whether a step of a reload that ended with `status` failed for a reason
// that passes (D-292): out of memory does, and the reload is retried with
// the back-off; any other failure refuses the new configuration (DI 12).
[[nodiscard]] bool reload_failure_passes(const Status& status) noexcept;

// Whether the running configuration's file could be held for a reload
// through the detach (D-223), and if not, whether that passes (D-292).
struct HoldVerdict {
    bool held = false;
    bool passes = false;
    std::string_view reason;  // empty when held
};

// The verdict from opening the store (`store`), holding the running
// version's file (`file`, not looked at when the store failed) and whether
// that file carries the running `config_id`. A store that cannot be opened
// for an I/O error or exhaustion (ruling Q14, narrowing 10A), memory or
// descriptors that ran out (RESOURCE_EXHAUSTED, whose message is
// the reason) and an I/O error on the file (IO_ERROR) pass; a file that
// cannot be held otherwise (missing, not a regular file, permissions), a
// store that cannot be opened otherwise (denied, missing, not a
// directory), or a file of another `config_id`, refuses the reload (the owner's
// rulings 10A, 12A; `hold_open_status` gives the file's status from errno).
[[nodiscard]] HoldVerdict hold_verdict(const Status& store, const Status& file,
                                       bool same_config_id) noexcept;

// The reason the recovery from a start that failed with `message` logs
// (D-292, 11B): "the start failed: " and the message, built in `out`; the
// message alone, a literal that needs no memory, or "the start failed" when
// it is empty, if `out` cannot get the memory. Never empty. The view is of
// `out` or of a literal; `out` must outlive it unchanged. A template for the
// string's allocator, so that the fallback can be tested.
template <class String>
[[nodiscard]] std::string_view start_failed_reason(
    String& out, std::string_view message) noexcept {
    constexpr std::string_view START_FAILED = "the start failed";
    try {
        out.assign(START_FAILED);
        if (!message.empty()) {
            out.append(": ");
            out.append(message);
        }
        return {out.data(), out.size()};
    } catch (const std::bad_alloc&) {
        out.clear();
        return message.empty() ? START_FAILED : message;
    }
}

// What a failure to open the store at the start leads to (D-320, #442).
enum class StoreOpenVerdict : std::uint8_t {
    // A store present but unusable (a link loop, too long a path, not a
    // directory, no permission): a deployment fault a retry does not mend.
    // The driver attaches and refuses, CASE `store_unusable`.
    REFUSE_UNUSABLE,
    // An I/O error or exhaustion, which may pass (D-292): idle, counted in
    // the failing episode with its repeated WARNING.
    IDLE_PASSING,
    // No store (NOT_FOUND) or any other status: idle, as before.
    IDLE,
};

// The verdict for the code of the store's failed open: FAILED_PRECONDITION
// and PERMISSION_DENIED refuse, IO_ERROR and RESOURCE_EXHAUSTED pass, any
// other idles.
[[nodiscard]] StoreOpenVerdict store_open_verdict(StatusCode code) noexcept;

// An episode of failures that pass, with a WARNING repeated every period:
// a load or reload that keeps failing (D-320, #432), or scada-tagd seen
// down (D-327, #502). It keeps the consecutive failures, the wall and
// monotonic times of the first, the latest reason and `config_id`, and
// when its WARNING is due. The main thread logs the WARNING each time
// `warning_due` says so, and the episode's end only when a WARNING was
// logged. Not thread-safe: the main thread's.
//
// The first WARNING of an episode is due `first_delay_ns` after its first
// failure (a period for a load, 0 for scada-tagd), but never less than a
// period after the last WARNING of any episode: an episode that begins
// and ends again and again warns at most once a period (D-327).
class FailingEpisode {
public:
    // `period_ns`, how often the WARNING is logged, must be positive
    // (DriverSettings::failing_warning_period_ns, checked by the Driver);
    // `first_delay_ns`, from 0 to the period; a value outside is clamped.
    explicit FailingEpisode(std::int64_t period_ns) noexcept
        : FailingEpisode(period_ns, period_ns) {}
    FailingEpisode(std::int64_t period_ns,
                   std::int64_t first_delay_ns) noexcept;

    // A failure at monotonic `now_ns` and wall `wall_ns` (both ns). Begins
    // an episode when none is active; true then. Keeps the reason and
    // `config_id` given, or none without the memory.
    bool failed(std::string_view reason, std::string_view config_id,
                std::int64_t now_ns, std::int64_t wall_ns) noexcept;
    [[nodiscard]] bool active() const noexcept { return count_ > 0; }
    // The monotonic time the next WARNING is due; INT64_MAX when inactive.
    [[nodiscard]] std::int64_t due_ns() const noexcept;
    // True when a WARNING is due at `now_ns`; the next one is then due a
    // period later. False when inactive.
    [[nodiscard]] bool warning_due(std::int64_t now_ns) noexcept;
    // Ends the episode. True when a WARNING was logged in it, so that its
    // end is logged. Inactive afterwards; ending an inactive one is false.
    bool end() noexcept;

    [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
    [[nodiscard]] std::int64_t first_wall_ns() const noexcept {
        return first_wall_ns_;
    }
    // The monotonic time of the first failure (ns); 0 when inactive.
    [[nodiscard]] std::int64_t first_ns() const noexcept { return first_ns_; }
    [[nodiscard]] std::string_view reason() const noexcept { return reason_; }
    [[nodiscard]] std::string_view config_id() const noexcept {
        return config_id_;
    }

private:
    std::int64_t period_ns_;
    std::int64_t first_delay_ns_;
    std::uint64_t count_ = 0;
    std::int64_t first_wall_ns_ = 0;
    std::int64_t first_ns_ = 0;
    // The time of the last WARNING of any episode; none before the first.
    std::optional<std::int64_t> last_warning_ns_;
    std::int64_t due_ns_ = 0;
    bool warned_ = false;
    std::string reason_;
    std::string config_id_;
};

// "YYYY-MM-DDTHH:MM:SSZ" for `realtime_ns` (ns since the epoch, UTC),
// seconds truncated; years outside 0 to 9999 are clamped to them. Calendar
// arithmetic, as the logger's `append_utc_time` (D-315), which formats to
// the millisecond into its own bounded text in a private header of
// libscada-common; one shared helper is left for a later change (the C++
// review of PR 493).
inline constexpr std::size_t UTC_TEXT_SIZE = 20;
[[nodiscard]] std::array<char, UTC_TEXT_SIZE> utc_text(
    std::int64_t realtime_ns) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_START_WAIT_H
