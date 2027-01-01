#ifndef SCADA_CONF_DEFAULTS_H
#define SCADA_CONF_DEFAULTS_H

// The defaults of the configuration keys that the validator and the drivers
// both read (configuration schemas contract 3, 4.1, 4.6, 4.7, 4.10, 7.1,
// 7.2, A.1; decision D-185): one place for each, so that a tree validated with
// a default runs with the same one. Header only, constants only: it adds no
// code to a driver that includes it.
//
// A test pins each value to the number in the contract's text, so that a
// change to either is seen (`DefaultsTest`). Durations are nanoseconds.

#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

namespace scada::conf::defaults {

inline constexpr std::int64_t MILLISECOND = 1'000'000;
inline constexpr std::int64_t SECOND = 1'000 * MILLISECOND;

// --- Channel (4.6, 4.10) -------------------------------------------------

// The poll groups of a channel that gives none: name, period, priority.
struct PollGroup {
    std::string_view name;
    std::int64_t period_ns;
    std::int64_t priority;
};
inline constexpr std::array<PollGroup, 3> POLL_GROUPS{{
    {.name = "fast", .period_ns = 200 * MILLISECOND, .priority = 1},
    {.name = "normal", .period_ns = 1 * SECOND, .priority = 2},
    {.name = "slow", .period_ns = 10 * SECOND, .priority = 3},
}};
inline constexpr std::int64_t RECONNECT_MIN_NS = 1 * SECOND;    // 4.6
inline constexpr std::int64_t RECONNECT_MAX_NS = 30 * SECOND;   // 4.6
inline constexpr std::int64_t LOST_AFTER_TIMEOUTS = 3;          // 4.6
inline constexpr std::int64_t MAX_PENDING_WRITES = 16;          // 4.6
inline constexpr std::int64_t CONNECT_TIMEOUT_NS = 3 * SECOND;  // 4.10, A.1
// Channel and device pacing (4.6).
inline constexpr std::int64_t MIN_REQUEST_INTERVAL_NS = 0;
inline constexpr std::int64_t MIN_WRITE_INTERVAL_NS = 0;
inline constexpr bool ENABLED = true;  // channel and device (4.6)

// --- Device (4.6, 4.10) --------------------------------------------------

inline constexpr std::int64_t TIMEOUT_NS = 1 * SECOND;  // 4.6, 4.11
// `write_timeout` defaults to the device's `timeout` (4.6).
inline constexpr std::int64_t WRITE_TIMEOUT_PER_VALUE_NS = 0;
inline constexpr std::int64_t RETRIES = 2;
inline constexpr std::int64_t BUSY_RETRIES = 3;
inline constexpr std::int64_t DEMOTE_AFTER = 3;
inline constexpr std::int64_t BACKOFF_NS = 10 * SECOND;
inline constexpr std::int64_t BACKOFF_MAX_NS = 300 * SECOND;
inline constexpr std::int64_t STARTUP_GRACE_NS = 0;
// `keepalive` and `idle_timeout`: the template's, else none (4.6).

// --- Point (4.7) ---------------------------------------------------------

// A point without `poll_group` is in this one.
inline constexpr std::string_view POLL_GROUP = "normal";
// The default `max_age` is this many periods of the point's poll group.
inline constexpr std::int64_t MAX_AGE_PERIODS = 3;
// `write_limits` of an `nvm` point that gives none.
inline constexpr std::int64_t NVM_WRITE_MIN_INTERVAL_NS = 3'600 * SECOND;
inline constexpr std::int64_t NVM_WRITE_MAX_PER_DAY = 10;

// --- Output (7.2) --------------------------------------------------------

inline constexpr std::int64_t SELECT_TIMEOUT_NS = 30 * SECOND;
inline constexpr std::int64_t FEEDBACK_TIMEOUT_NS = 10 * SECOND;
// The fail-safe repeats, in the form the expanded file carries them (13.3;
// the validator resolves them, D-192, and a driver reads the result).
inline constexpr std::string_view FAILSAFE_RETRY = "5s";
inline constexpr std::string_view FAILSAFE_MAX_REFUSALS = "3";
// The fail-safe latch of control lost (D-401), in the same form:
// `latch_after` for a `safe` or `release` control-loss action (0, off, for
// `hold`), `latch_window` and `latch_clear_after`.
inline constexpr std::string_view LATCH_AFTER = "3";
inline constexpr std::string_view LATCH_AFTER_OFF = "0";
inline constexpr std::string_view LATCH_WINDOW = "10m";
inline constexpr std::string_view LATCH_CLEAR_AFTER = "30m";

// --- Area (7.1) ------------------------------------------------------------

// `authority.local_blocks_auto`, in the form the expanded file carries it
// (13.3; the validator resolves it per output, and a driver reads the
// result).
inline constexpr std::string_view LOCAL_BLOCKS_AUTO = "false";

// --- Process settings (3), in the form the expanded file carries them ----

// `data_plane.generation_change_limit`: the time limit of a coordinated
// restart (reference 5.5).
inline constexpr std::string_view GENERATION_CHANGE_LIMIT = "5s";
// `data_plane.processes.<process>.control_attach_grace` (driver interface
// contract 8.13.2).
inline constexpr std::string_view CONTROL_ATTACH_GRACE = "60s";
// `realtime.io_priority`: the `SCHED_FIFO` priority of the `scada-io` scan
// thread, above every control task (9.1; CF-906 compares with it). As a
// number for the validator and as text for the expanded file.
inline constexpr std::int64_t IO_PRIORITY = 95;
inline constexpr std::string_view IO_PRIORITY_TEXT = "95";
// `realtime.cpus` has no default: none means no CPU isolation.

// --- System and Modbus (4.1, A.1), read by the validator -----------------

// `limits.max_devices_per_channel` of system.yaml.
inline constexpr std::int64_t MAX_DEVICES_PER_CHANNEL = 247;
// The port of a Modbus `tcp` or `rtu_over_tcp` channel that gives none.
inline constexpr std::int64_t MODBUS_PORT = 502;

}  // namespace scada::conf::defaults

#endif  // SCADA_CONF_DEFAULTS_H
