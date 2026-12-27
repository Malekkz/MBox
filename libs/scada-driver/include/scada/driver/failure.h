#ifndef SCADA_DRIVER_FAILURE_H
#define SCADA_DRIVER_FAILURE_H

// Device states and failure accounting (driver interface contract 3.5, 7.4).
// A device is demoted after `demote_after` consecutive failed requests,
// counted across poll groups, once per request after its retries; devices
// that share a unit id share one count. A demoted device is probed every
// `backoff`, doubling to `backoff_max`; a probe that succeeds recovers it.
// On `tcp`, a run of consecutive read timeouts that spans every live unit
// is a lost connection (7.3, R-15). Pure logic over an injected clock; the
// worker applies it at each transaction boundary.

#include "scada/common/realtime.h"
#include "scada/conf/defaults.h"
#include "scada/driver/carry_types.h"

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace scada::driver {

// `sys.dev.<device>.state` (3.5). Not `DeviceState` of 2.2 (exchange.h),
// which is a protocol's mutable state of a device.
enum class DeviceStatus : std::uint8_t {
    DISABLED = 0,
    CONNECTING = 1,
    INITIALISING = 2,
    RUNNING = 3,
    DEMOTED = 4,
    MISMATCH = 5,
    REFUSING = 6,
};

// A time that never comes, for a bound left unset.
inline constexpr std::int64_t NEVER_NS =
    std::numeric_limits<std::int64_t>::max();
// The defaults are the contract's, from one table (D-185).
inline constexpr std::int64_t DEFAULT_TIMEOUT_NS = conf::defaults::TIMEOUT_NS;
inline constexpr std::int64_t DEFAULT_BACKOFF_NS = conf::defaults::BACKOFF_NS;
inline constexpr std::int64_t DEFAULT_BACKOFF_MAX_NS =
    conf::defaults::BACKOFF_MAX_NS;

// The failure keys of a device (CS 4.6), with their defaults.
struct FailureRules {
    std::int64_t timeout_ns = DEFAULT_TIMEOUT_NS;
    // `write_timeout`: the compile step gives it `timeout`'s value when it
    // is not set (CS 4.11).
    std::int64_t write_timeout_ns = DEFAULT_TIMEOUT_NS;
    // `write_timeout_per_value` (CS 4.11): added to `write_timeout` for
    // each protocol unit a write carries; 0 by default.
    std::int64_t write_timeout_per_value_ns =
        conf::defaults::WRITE_TIMEOUT_PER_VALUE_NS;
    std::uint8_t retries = conf::defaults::RETRIES;
    std::uint8_t busy_retries = conf::defaults::BUSY_RETRIES;
    std::uint8_t demote_after = conf::defaults::DEMOTE_AFTER;
    std::int64_t backoff_ns = DEFAULT_BACKOFF_NS;
    std::int64_t backoff_max_ns = DEFAULT_BACKOFF_MAX_NS;
    std::int64_t startup_grace_ns = conf::defaults::STARTUP_GRACE_NS;
};

// The time a write step of `units` protocol units waits for its answer
// (CS 4.11; D-180): `write_timeout` plus `write_timeout_per_value` per
// unit, saturated; a negative key counts as 0.
SCADA_RT [[nodiscard]] std::int64_t write_timeout_ns(
    const FailureRules& rules, std::uint64_t units) noexcept;

// How one request ended, after its retries (7.4).
enum class RequestEnd : std::uint8_t {
    ANSWERED = 1,  // any valid answer: samples, an exception, ABSENT, ...
    FAILED,        // a timeout, a broken answer, a gateway without its unit
    NOT_COUNTED,   // busy: neither a failure nor an answer
};

// The failure state of the devices of one channel.
class FailureTracker {
public:
    // One entry per device: its unit id and rules. Allocates.
    struct Device {
        std::uint32_t unit_id = 0;
        // A unit of its own (`CompiledDevice::OWN_UNIT`): shares its count
        // with no other device, whatever `unit_id` says (review H5).
        bool own_unit = false;
        FailureRules rules;
        bool enabled = true;
        bool has_poll_group = true;  // at least one point in a poll group
        bool identify = false;       // has identity checks (3.6; D-147)
        // Its plan can probe it without reading a side-effect or exclusive
        // range (`probeable`, plan.h; D-366). Unset, it is never probed: a
        // demoted or refusing device leaves its state only at a connect.
        bool probeable = true;
        // With `identify`: how long a pending check may take before a value
        // it cannot read is a mismatch (ruling item 2), from
        // `identity_wait_ns()` (identity_setup.h). Unset, never: the check
        // stays pending and nothing of the device is published, rather than
        // a mismatch at once (review of PR 171).
        std::int64_t identity_wait_ns = NEVER_NS;
        // A restart re-arms the grace once until this long passes without
        // another (item 6), from `full_period_ns()`. Unset, never: the grace
        // is re-armed by the first restart only, never by every one.
        std::int64_t full_period_ns = NEVER_NS;
    };
    // `lost_after_timeouts` is the channel's key (CS) on `tcp`, and 0 where
    // read timeouts never close the connection (serial, `rtu_over_tcp`).
    explicit FailureTracker(std::vector<Device> devices,
                            std::uint32_t lost_after_timeouts = 0);

    // A connection was made at `now_ns`: every enabled device starts its
    // grace and is INITIALISING, but a demoted one is DEMOTED again with its
    // probe schedule; failure counts are kept (7.3, 7.4). A demoted or
    // refusing device that is not `probeable` is INITIALISING too, since
    // nothing else would ever poll it again (D-366). An INITIALISING device
    // with identity checks has its check pending (D-147).
    void connected(std::int64_t now_ns) noexcept;

    // The connection is lost: every enabled device is CONNECTING (7.3); a
    // demoted one stays demoted for the next connect.
    void lost() noexcept;

    // A reload (DI 3.2, 12; D-216), at the worker's boundary: each device
    // of `devices` (one per device of this tracker, by name from `old`)
    // takes its old device's state, demotion, back-off, probe schedule and
    // epoch, and its unit's failure count; one with `reset` starts again,
    // as a connect starts it when `connected` (INITIALISING with its grace
    // and its check pending), else CONNECTING or DISABLED, its epoch moved
    // past its old one so that no order checked before is executed. The run
    // of consecutive time-outs (7.3) starts empty. Never allocates.
    void take_over(const FailureTracker& old,
                   std::span<const DeviceCarry> devices, bool connected,
                   std::int64_t now_ns) noexcept;

    // A close the driver made itself was followed by a reconnect within
    // `connect_timeout` (7.3): states, counts and grace are kept; only the
    // run of consecutive timeouts is emptied. A pending identity check stays
    // pending, and none is started (D-147).
    void resumed() noexcept;

    // What a read time-out after its retries did.
    struct TimeoutEnd {
        bool lost = false;     // the connection is lost (7.3)
        bool demoted = false;  // some device was demoted (7.4)
    };

    // A planned read of a poll group or a keep-alive of `device` timed out
    // after its retries at `now_ns` (7.3, 7.4). First it adds one to the run
    // of consecutive time-outs and records its unit id; the connection is
    // lost when the run holds at least `lost_after_timeouts` requests and
    // its unit ids include every eligible one (those with a device
    // INITIALISING or RUNNING that has a poll group; with none eligible, the
    // run's length alone decides). A time-out that loses the connection is
    // not counted toward demotion (the lead's ruling, D-139); any other is
    // counted as `request_ended` FAILED does. Identity reads, READ_NOW and
    // probes are not passed here. With the rule off, only the count.
    SCADA_RT TimeoutEnd read_timed_out(std::uint32_t device,
                                       std::int64_t now_ns) noexcept;

    // A probe of a demoted or refusing `device` timed out at `now_ns`, no
    // byte of an answer by its time-out (7.3; D-375). While no unit is
    // eligible (as `read_timed_out` defines it) the probe adds one to the
    // run, and the connection is lost when the run holds at least
    // `lost_after_timeouts` requests; such a probe does not double the
    // back-off and keeps its due time (as D-139 counts no demotion for the
    // read that loses), so the device is probed again at once on the next
    // connection.
    // Otherwise, or with the rule off, it adds nothing (D-140) and ends as
    // `probe_ended` with no answer does. A probe cut short to its window,
    // or answered (`probe_answer_seen`), is never passed here.
    SCADA_RT TimeoutEnd probe_timed_out(std::uint32_t device,
                                        std::int64_t now_ns) noexcept;

    // A probe of a demoted or refusing device was answered, with data or
    // by a gateway's exception (0x0A, 0x0B). It empties the run exactly when
    // its time-out would have added to it: while no unit is eligible
    // (D-375). Otherwise it neither empties nor adds (D-140, R10). Call it
    // before `probe_ended`, which may make the device eligible again. True
    // when no unit was eligible: the answer then also counts as the valid
    // answer of the connection for the reconnect back-off (7.3).
    SCADA_RT bool probe_answer_seen() noexcept;

    // Any valid answer from any unit, an exception answer included, empties
    // the run (7.3).
    SCADA_RT void answer_seen() noexcept;

    // The failure count of `device`'s unit (7.4): its failures counted since
    // its last answer, shared by the devices of the unit. 0 for an unknown
    // device.
    [[nodiscard]] std::uint32_t failure_count(
        std::uint32_t device) const noexcept {
        return device < devices_.size() ? count_of(device) : 0;
    }

    // The requests in the run of consecutive timeouts.
    [[nodiscard]] std::uint32_t timeout_run() const noexcept {
        return run_length_;
    }

    // The end of a polled request of `device` at `now_ns`. A failure
    // outside the device's grace adds one to its unit's count; an answer
    // empties it. Every device of the unit whose own `demote_after` the
    // count reaches is demoted; one that a probe recovered and that no poll
    // answered since has its back-off doubled first, up to `backoff_max`, so
    // that a unit that answers probes and no poll does not flap at the same
    // rate for ever (review G6). An answer makes an INITIALISING device
    // RUNNING, but not while its identity check is pending (review M4).
    // Returns true when some device was demoted by this call.
    SCADA_RT bool request_ended(std::uint32_t device, RequestEnd end,
                                std::int64_t now_ns) noexcept;

    // A polled or identity read of `device` was answered at `now_ns` with
    // a refusal of service (2.2: a whole-answer DEVICE_INVALID marked
    // REJECTED_MODE; Modbus exception 04). It is an answer: the unit's
    // count empties, and an INITIALISING device stays so, its check not
    // passed. Outside the grace it starts or continues the run of refusals;
    // once the run has lasted a full poll period (every request of it
    // refused) the device is REFUSING (3.5, 7.4; D-278): not polled, probed
    // every `backoff` as a demoted device is. Returns true when the device
    // entered REFUSING by this call.
    SCADA_RT bool refused_service(std::uint32_t device,
                                  std::int64_t now_ns) noexcept;

    // The end of a probe of a demoted or refusing `device` (7.4). For a
    // demoted one, for every demoted device of its unit: an answer, a
    // refusal of service included, recovers them to INITIALISING, with
    // their identity check pending, and empties the count (the owner's
    // ruling on #364); a failure doubles their back-off, up to
    // `backoff_max`. For a refusing one, that device alone: an answer that
    // is not a refusal recovers it to INITIALISING likewise; a refusal or a
    // failure doubles its back-off. The back-off is reset only by a poll
    // that answered.
    SCADA_RT void probe_ended(std::uint32_t device, bool answered,
                              std::int64_t now_ns,
                              bool refused = false) noexcept;

    // The end of an identity read of `device` at `now_ns`, after its
    // retries (D-147; DI 7.3). It neither adds to the run of consecutive
    // time-outs nor empties it. A failure outside the grace counts toward
    // the unit's demotion as a polled read's does (`request_ended`), so a
    // dead device is DEMOTED, never MISMATCH. An answer empties the unit's
    // count, but makes no device RUNNING and resets no back-off: a unit
    // that answers its identity and nothing else is not seen to recover.
    // For a device INITIALISING, RUNNING or MISMATCH; returns true when some
    // device was demoted.
    SCADA_RT bool identity_ended(std::uint32_t device, RequestEnd end,
                                 std::int64_t now_ns) noexcept;

    // The identity check of `device` matched (or failed with `warn`): it is
    // no longer pending; a device in MISMATCH is INITIALISING again, and
    // RUNNING only once a poll answers (D-147).
    SCADA_RT void identity_passed(std::uint32_t device) noexcept;

    // The identity check of an INITIALISING or MISMATCH `device` failed with
    // `refuse` at `now_ns`: MISMATCH, its check due again after `backoff`,
    // which does not grow (DI 3.6), whether it entered MISMATCH now or a
    // re-check failed (review M5).
    SCADA_RT void identity_mismatched(std::uint32_t device,
                                      std::int64_t now_ns) noexcept;

    // A restart of `device` was detected at `now_ns` (D-147): every RUNNING
    // device of its unit is INITIALISING again, with its identity check
    // pending; the grace starts again, unless the unit restarted less than
    // `full_period_ns` ago (once until a full period of every group passes
    // without a restart, ruling item 6). A device INITIALISING, DEMOTED or
    // MISMATCH is left as it is.
    SCADA_RT void restarted(std::uint32_t device, std::int64_t now_ns) noexcept;

    // The identity check of `device` is pending: no verdict since the
    // connect, recovery or restart that started it.
    [[nodiscard]] bool identity_pending(std::uint32_t device) const noexcept;
    // When the pending check began (a connect, a recovery, a restart, or a
    // MISMATCH re-check falling due) and when it is to end (ruling item 2).
    [[nodiscard]] std::int64_t identity_since_ns(
        std::uint32_t device) const noexcept;
    [[nodiscard]] std::int64_t identity_deadline_ns(
        std::uint32_t device) const noexcept;

    [[nodiscard]] DeviceStatus state(std::uint32_t device) const noexcept;
    // False from a recovery that a probe answered by a refusal of service
    // made, until an answer that is no refusal: the device left DEMOTED but
    // has not served yet, so no "recovered" is logged (11.3; D-278).
    [[nodiscard]] SCADA_RT bool served(std::uint32_t device) const noexcept;
    // The device's epoch: moved by every change of its state, a restart
    // (INITIALISING), a lost connection (CONNECTING) and every other, and
    // by nothing else; a close followed by a reconnect within
    // `connect_timeout` keeps it (7.3, test 41). The worker publishes it
    // with the state for check 8, and an order is refused at execution
    // when it moved since (D-180, D-181). 0 for an unknown device.
    [[nodiscard]] std::uint64_t epoch(std::uint32_t device) const noexcept;
    // When a demoted device's next probe is due, or a MISMATCH device's
    // next identity check.
    [[nodiscard]] std::int64_t probe_due_ns(
        std::uint32_t device) const noexcept;
    // The consecutive failures counted for the device's unit id.
    [[nodiscard]] std::uint32_t failures(std::uint32_t device) const noexcept;
    // The device is polled: INITIALISING or RUNNING.
    [[nodiscard]] bool polled(std::uint32_t device) const noexcept;
    // The device is probed: the demoted device that probes for its unit
    // (the first demoted `probeable` one of the unit, in device order), or
    // a refusing `probeable` device, which probes for itself. Never one
    // that is not `probeable` (D-366).
    [[nodiscard]] bool probes_for_unit(std::uint32_t device) const noexcept;

private:
    struct Run {
        DeviceStatus state = DeviceStatus::CONNECTING;
        std::int64_t grace_until_ns = 0;
        std::int64_t backoff_ns = 0;
        std::int64_t probe_due_ns = 0;
        bool demoted = false;   // kept across a lost connection
        bool refusing = false;  // REFUSING, kept likewise (3.5; D-278)
        bool served = true;     // see served()
        // The start of the current run of answers that refuse service
        // (2.2: DEVICE_INVALID marked REJECTED_MODE), at the earliest at the
        // end of the grace; NO_REFUSAL when there is none.
        std::int64_t refusing_since_ns = NO_REFUSAL;
        // Recovered by a probe, and no poll answered since (review G6).
        bool probe_recovered = false;
        bool identity_pending = false;  // D-147
        std::int64_t identity_since_ns = 0;
        // When its unit last restarted; NO_RESTART before the first.
        std::int64_t last_restart_ns = NO_RESTART;
        // Every change of `state` since the start: the device's epoch.
        std::uint64_t changes = 0;
    };

    // Sets `run`'s state, moving its epoch when the state changes.
    static void enter(Run& run, DeviceStatus state) noexcept;

    static constexpr std::int64_t NO_RESTART =
        std::numeric_limits<std::int64_t>::min();
    static constexpr std::int64_t NO_REFUSAL =
        std::numeric_limits<std::int64_t>::min();

    // A probe recovered `device` at `now_ns`: INITIALISING, its check
    // pending, no longer demoted or refusing.
    // `served`: by an answer that is no refusal.
    SCADA_RT void recover(std::uint32_t device, std::int64_t now_ns,
                          bool served) noexcept;

    // An enabled `device` at a connect at `now_ns` (`connected`).
    void connect_device(std::uint32_t device, std::int64_t now_ns) noexcept;

    // The check of `device` is pending from `now_ns` (with `identify`).
    void begin_check(std::uint32_t device, std::int64_t now_ns) noexcept;

    // Adds a failure of `device` outside its grace to its unit's count and
    // demotes every device of the unit whose limit it reaches; true when
    // one was.
    bool count_failure(std::uint32_t device, std::int64_t now_ns) noexcept;

    // INITIALISING, RUNNING or MISMATCH: a device whose failures count.
    [[nodiscard]] bool counted(std::uint32_t device) const noexcept;

    // Adds the time-out of `device` to the run; true when the connection is
    // lost.
    bool add_to_run(std::uint32_t device) noexcept;

    // True when every eligible unit (7.3) is in the run; with none
    // eligible, true.
    [[nodiscard]] bool run_holds_every_eligible_unit() const noexcept;

    // True when some unit is eligible (7.3).
    [[nodiscard]] bool any_eligible() const noexcept;

    // INITIALISING or RUNNING with a poll group and no identity check
    // pending: a device whose unit is eligible (7.3; review S8).
    [[nodiscard]] bool eligible(std::uint32_t device) const noexcept;

    // Index into units_ of each device.
    [[nodiscard]] std::uint32_t& count_of(std::uint32_t device) noexcept;
    [[nodiscard]] std::uint32_t count_of(std::uint32_t device) const noexcept;

    std::vector<Device> devices_;
    std::vector<Run> runs_;
    std::vector<std::uint32_t> unit_index_;  // per device
    std::vector<std::uint32_t> counts_;      // per distinct unit id
    std::uint32_t lost_after_ = 0;
    std::uint32_t run_length_ = 0;
    std::vector<bool> run_units_;  // per distinct unit id: in the run
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_FAILURE_H
