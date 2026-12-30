#ifndef SCADA_DRIVER_COMMAND_CHECK_H
#define SCADA_DRIVER_COMMAND_CHECK_H

// The checks of a write request on the command thread (driver interface
// contract 8.2, checks 2 to 9; decisions D-92, D-150). Review by a person:
// this is command handling.
//
// The first check that fails answers the request and stops it; nothing is
// sent to the device. Every check runs for every source. The library made
// check 1 (expiry, lifetime, a valid record) before the request was taken;
// check 10 (room in the worker's order queue) and check 11 (on the worker)
// come after these.
//
// Nothing here sends, posts or writes anything: `check_request` decides,
// from the request, its resolved target and what `CommandReads` reads at
// the check, and the command thread acts on the answer.

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/scada_tag.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace scada::driver {

// The reason of a result (DI 8.8, D-85): `protocol_error` is the reason
// shifted 16 bits left, or'd with the device's raw code.
// NOLINTNEXTLINE(performance-enum-size): the contract's range is 0 to 32767
enum class Reason : std::uint16_t {
    NONE = 0,
    ALREADY_IN_POSITION = 1,
    NOTHING_TO_CANCEL = 2,
    UNKNOWN_TARGET = 10,
    WRONG_CONTROL_MODEL = 11,
    INVALID_VALUE = 12,
    NOT_SELECTED = 13,
    ALREADY_SELECTED = 14,
    SELECTION_MISMATCH = 15,
    SELECT_FAILED = 16,
    CONFIG_MISMATCH = 17,
    RATE_LIMITED = 18,
    BUSY = 19,
    REJECTED_INTERLOCK = 20,
    REJECTED_SYNCHROCHECK = 21,
    REJECTED_LOCAL = 22,
    REJECTED_MODE = 23,
    NOT_SUPPORTED = 24,
    COMM_FAIL = 25,
    SELECT_EXPIRED = 26,
    DEVICE_UNAVAILABLE = 27,
    SELECTED = 28,
    PARTIAL = 30,
    DEVICE_FAULT = 31,
    NO_RESPONSE = 40,
    TIMEOUT_CONFIRM = 41,
    TIMEOUT_TERMINATION = 42,
    EXPIRED_BEFORE_SEND = 50,
    NOT_STARTED = 60,
    LOCAL_AUTHORITY = 70,
};

// `protocol_error` of a result (D-85): `reason` in the upper half, the
// device's `raw` code in the lower; a raw code wider than 16 bits is
// 0xFFFF.
[[nodiscard]] std::int32_t protocol_error(Reason reason,
                                          std::uint32_t raw = 0) noexcept;

// An answer to a request: its status (SCADA_RESULT_*) and reason.
struct Answer {
    std::uint8_t status = SCADA_RESULT_OK;
    Reason reason = Reason::NONE;
    std::uint32_t raw = 0;

    friend bool operator==(const Answer&, const Answer&) = default;
};

// The flags of a read that checks 5 and 6 count: every flag but LOCAL_TIME
// and TIME_UNCERTAIN, which describe the timestamp, not the value (the
// committee's ruling c59 on #136, D-362). TD 6 has every owner's write
// without a device time set LOCAL_TIME, so a mode tag written by
// `scada-cmd` always carries it. Check 5's mode read (O-2 and the
// fail-safe's AUTO read included), check 6's panel read (R-20 and R-21
// included) and a selection's lapse on a mode change use these.
[[nodiscard]] constexpr std::uint16_t authority_flags(
    std::uint16_t flags) noexcept {
    return static_cast<std::uint16_t>(
        flags & ~static_cast<unsigned>(SCADA_FLAG_LOCAL_TIME |
                                       SCADA_FLAG_TIME_UNCERTAIN));
}

// The flags of a read that the rate's reference counts: every flag but
// LOCAL_TIME (#197). TIME_UNCERTAIN still fails it: a value taken at a time
// that may be wrong is no reference for a rate (ruling c59, D-362).
[[nodiscard]] constexpr std::uint16_t reference_flags(
    std::uint16_t flags) noexcept {
    return static_cast<std::uint16_t>(
        flags & ~static_cast<unsigned>(SCADA_FLAG_LOCAL_TIME));
}

// The modes of an output's mode tag (DI 8.2, check 5; coding agreed with CS).
enum class OutputMode : std::uint8_t { AUTO = 1, MANUAL = 2, REMOTE = 3 };

// A read of a tag at a check: the library's return code and the value.
struct TagReading {
    int code = SCADA_E_NOT_FOUND;
    scada_value value{};
};

// Whether a read of an output's mode tag is AUTO, as check 5 judges it for
// an AUTO request and 8.13.2 rule 1 for control lost (ruling O-2): SCADA_OK,
// INT64, a stored AUTO, and GOOD with no flag but LOCAL_TIME, or BAD with
// OWNER_DOWN as the only flag (`scada-cmd` down too). Anything else, a
// region that could not be mapped included, is not AUTO.
SCADA_RT [[nodiscard]] bool mode_reads_auto(const TagReading& mode) noexcept;

// The reads the checks make, at the check (DI 8.2): the output's mode tag
// (`<output>.mode`, CS 12.5; owned by `scada-cmd`, by the tests in phase 2)
// and the panel input of its area. The command thread reads the tag
// database; a unit test gives what it wants.
class CommandReads {
public:
    CommandReads() = default;
    CommandReads(const CommandReads&) = delete;
    CommandReads& operator=(const CommandReads&) = delete;
    CommandReads(CommandReads&&) = delete;
    CommandReads& operator=(CommandReads&&) = delete;
    virtual ~CommandReads() = default;

    [[nodiscard]] virtual TagReading mode(
        const CompiledOutput& output) noexcept = 0;
    [[nodiscard]] virtual TagReading panel(
        const CompiledOutput& output) noexcept = 0;
    // The output's target tag, for the rate of a first write (D-150).
    [[nodiscard]] virtual TagReading target(
        const CompiledOutput& output) noexcept = 0;
};

// The write limits of one point (DI 8.9; CS `write_limits`): at least
// `min_interval` between writes, at most `max_per_day` in any 24 h, a
// write counted when its first byte is sent. Counted in memory only: a
// restart starts a new count, so a driver in a crash loop may make
// `max_per_day` writes in each life (8.9 allows it). The 24 h are a
// sliding window over the times of the last `max_per_day` writes (D-150).
//
// Check 9 reserves a write: an order queued, not yet sent, holds its place,
// so that queued orders never pass the limits together (the lead's ruling
// on PR 193, S1). Every accepted order ends in exactly one `release` (nothing
// of it was sent: BUSY, EXPIRED, COMM_FAIL before the first byte, a dropped
// order, a reconnect, a reload, the stop) or one `commit` (its first byte
// was sent). A reservation also ends at its request's expiry, after which
// nothing of it may be sent (DI 8.7), so a lost outcome cannot hold a place
// for ever (F1). A write that was sent is always counted, reserved or not
// (F2). One thread owns a limiter: the command thread, which the worker's
// outcome tells what was sent (D-150).
class WriteLimiter {
public:
    // Allocates the window and the reservations once, `max_per_day` times
    // at most MAX_WRITES_PER_DAY. Limits above that cap refuse every write
    // (fail closed): defence in depth, unreachable from a validated tree,
    // since validation (CF-204) and the compile (CF-641) refuse such a
    // value (CS 4.7; D-363). May throw std::bad_alloc.
    explicit WriteLimiter(WriteLimits limits);

    // True when the limits have no write, counted or reserved and not
    // expired, against a write at `now_ns` (monotonic).
    [[nodiscard]] bool allows(std::int64_t now_ns) const noexcept;

    // True when no write can be allowed before writes counted at `now_ns`
    // leave the 24 h window: the day's budget is spent by counted writes
    // alone (or the limits refuse every write). A refusal for
    // `min_interval`, or for writes only reserved, is not spent: it ends
    // when they do. A fail-safe write is FAILED only when this holds
    // (8.13.4; D-272).
    [[nodiscard]] bool spent_for_day(std::int64_t now_ns) const noexcept;

    // Reserves a write at `now_ns` for a request that expires at
    // `expiry_ns` (monotonic); false, and nothing reserved, when the limits
    // refuse it. A point with no limits keeps no reservation.
    [[nodiscard]] bool reserve(std::int64_t now_ns,
                               std::int64_t expiry_ns) noexcept;

    // Gives back the reservation of the request that expires at
    // `expiry_ns`: nothing of its write was sent. Nothing when it has none
    // (already expired, or never reserved).
    void release(std::int64_t expiry_ns) noexcept;

    // Counts a write whose first byte was sent at `sent_ns`, and ends the
    // reservation of its request (expiring at `expiry_ns`) if it holds one.
    // The write is counted whether or not a reservation was held.
    void commit(std::int64_t sent_ns, std::int64_t expiry_ns) noexcept;

    // At a reload (D-217): takes the writes `old` counted and the
    // reservations it holds, the latest first, as far as this limiter's
    // own capacity goes, so that a reload never gives a point a new write
    // budget, also when its limits changed. Replaces what this one held.
    // Allocates nothing.
    void take_history(const WriteLimiter& old) noexcept;

private:
    // The counted writes of the 24 h before `now_ns`.
    [[nodiscard]] std::size_t in_day(std::int64_t now_ns) const noexcept;
    // The reservations not expired at `now_ns`.
    [[nodiscard]] std::size_t live(std::int64_t now_ns) const noexcept;
    // Ends one reservation of `expiry_ns`, if there is one.
    void drop(std::int64_t expiry_ns) noexcept;

    WriteLimits limits_;
    bool refuse_all_ = false;          // limits above the cap
    std::vector<std::int64_t> times_;  // the last `max_per_day` writes, a ring
    std::size_t next_ = 0;             // where the next one goes
    std::size_t counted_ = 0;          // how many of `times_` are used
    // The expiries of orders not yet sent; never past its capacity.
    std::vector<std::int64_t> reserved_;
    bool any_ = false;          // a write was counted
    std::int64_t last_ns_ = 0;  // the last counted one
};

// The last value the driver accepted for an output (an order handed to the
// worker) and when, the reference of `limits.rate` (D-150).
struct AcceptedValue {
    TagValue value{};
    std::int64_t at_ns = 0;  // monotonic
};

// Why a selection ended (8.6, rule 3). The ones a selection's holder did
// not ask for are logged and counted (the committee on slice 7, Q6).
enum class SelectionEnd : std::uint8_t {
    NONE = 0,
    OPERATE,         // the OPERATE that names it, whatever its result
    CANCEL,          // the CANCEL that names it
    TIMEOUT,         // `select_timeout` passed (rule 5)
    MODE_CHANGE,     // the mode tag changed, or reads other than GOOD
    OWNER_DOWN,      // the mode tag's owner is down
    DEVICE_RESTART,  // the device's epoch moved (B1)
    RELOAD,          // a reload of the output or a generation change
    // The SELECT's OK could not be posted (refused, or dropped at its
    // request's expiry): its requester never learns of it, and nothing could
    // name it (the review of PR 229).
    ANSWER_LOST,
};
inline constexpr std::size_t SELECTION_ENDS = 9;

// A selection: the SELECT that made it, and what it was made against.
struct Selection {
    bool used = false;
    std::uint64_t request_id = 0;  // the SELECT's
    std::uint8_t source = 0;
    std::uint32_t user_id = 0;
    std::uint8_t value_type = 0;  // the SELECT's value, type and bit pattern
    std::uint64_t value = 0;
    std::int64_t made_ns = 0;   // monotonic
    std::int64_t until_ns = 0;  // made_ns + select_timeout
    // The mode tag at the SELECT, read as check 5 reads it: its change
    // count and its stored value, MANUAL (Q4).
    std::uint32_t mode_changes = 0;
    std::uint64_t mode_value = 0;
    std::uint64_t epoch = 0;  // the device's at the SELECT (B1)
};

// The target of a request, resolved by its tag handle (check 2). Null
// pointers: the handle names nothing of this driver that the operation
// can act on.
struct CheckTarget {
    const CompiledDevice* device = nullptr;
    const CompiledPoint* point = nullptr;
    const CompiledOutput* output = nullptr;       // null for a READ_NOW
    DeviceStatus state = DeviceStatus::DISABLED;  // the device's, now
    // The point's; check 9 reserves the write in it. A point with
    // `write_limits` and no limiter refuses every write (fail closed).
    WriteLimiter* limiter = nullptr;
    // For `limits.rate`: none since the start, or the last accepted value.
    const AcceptedValue* accepted = nullptr;
    // The request a READ_NOW of the point sends (`read_now_request`), found
    // once at the start (PR 219 S10); none: check 2 refuses NOT_SUPPORTED.
    // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::optional<std::uint32_t> read_now{};
    // The output's live selection, already found to hold (8.6; D-184);
    // none: nullopt.
    // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::optional<Selection> selection{};
    // A write order of the output is queued or in flight (a read-back is
    // not one): a SELECT is refused BUSY (the committee on slice 7, B2).
    bool writes_pending = false;
};

// What the checks decided: an answer the command thread posts at once, or
// an order for the worker (`order` true, `answer` unused), with the value
// requested and, for a setpoint, its raw value. An order of a point with a
// limiter holds a reservation in it.
struct CheckOutcome {
    bool order = false;
    Answer answer{};
    TagValue requested{};
    WriteValue value{};
    // A SELECT that passed: `answer` is OK, and the command thread makes
    // the selection (8.6, gateway select).
    bool select = false;
    // The request names the output's live selection, which ends, whatever
    // the answer (8.6, rule 3; Q2).
    bool ends_selection = false;
};

// Runs checks 2 to 9 of DI 8.2, in that order, on `request` and its
// `target` at `now_ns` (monotonic). Reads the target tag for the rate of a
// first AUTO or REMOTE write at check 4, the mode tag for check 5, and the
// panel input for check 6 when the request is AUTO and the output's area
// has `local_blocks_auto`. A READ_NOW takes checks 2 and 8 only. Check 7 is
// `selection_rule` on `target.selection` (8.6; D-184). A SELECT that passes
// is answered OK with `select` set and reserves nothing: check 9 only looks
// whether the limits would take a write now (the committee on slice 7, Q1).
[[nodiscard]] CheckOutcome check_request(const scada_write_request& request,
                                         const CheckTarget& target,
                                         CommandReads& reads,
                                         std::int64_t now_ns) noexcept;

// Check 6 (ruling R-16) for an AUTO request on `output`: true when its
// area does not block AUTO (`local_blocks_auto` false), or its panel input
// reads GOOD with no flag but LOCAL_TIME and not `panel_active`. Reads the
// panel input only when the area blocks AUTO. Anything else fails closed.
[[nodiscard]] bool auto_allowed(const CompiledOutput& output,
                                CommandReads& reads) noexcept;

// Check 6 on a reading of `output`'s panel input that the caller made, the
// rule of auto_allowed: the worker's re-check of an AUTO order right
// before its first byte (8.2 check 11, R-21). `panel` is not looked at when
// the area does not block AUTO.
SCADA_RT [[nodiscard]] bool auto_allowed_by(const CompiledOutput& output,
                                            const TagReading& panel) noexcept;

// The rules that convert a request's value for `output` on its target
// `point` (8.4): the point's tag type, `invert` and scaling, and the raw
// type of the output's `write.type`, else of the point.
[[nodiscard]] WriteRules write_rules(const CompiledPoint& point,
                                     const CompiledOutput& output) noexcept;

// The codes of a double's request (CS 7.2): 1 off or open, 2 on or closed.
inline constexpr std::int64_t DOUBLE_OPEN = 1;
inline constexpr std::int64_t DOUBLE_CLOSED = 2;

// What an order of `output` sends for a request that passed check 4 with
// `requested` (and, for a setpoint, its conversion `converted`; DI 8.3,
// 8.4; D-180, D-181): the list, and the raw value its VALUE steps carry.
// A setpoint: `value`, with the converted raw value. A single: `on` for
// true and `off` for false when the output has either list, otherwise
// `value` with the converted raw value: the state with the point's
// `invert` applied, in the point's raw width (`sends_converted_value`).
// An encoding is written as configured: CS A.5 states it per commanded
// value, so `invert` does not change which list is sent. A double: `on` for 2
// (closed), `off` for 1 (open). A step: `on` to raise (+1), `off` to lower
// (-1). A pulse and a trigger: `on`. Their lists carry fixed patterns; a list
// the output does not have is refused NOT_SUPPORTED when the worker takes the
// order. (OrderChoice is in compiled.h, which the fail-safe data uses.)
// True when an order of `output` carries the target's converted raw value
// (8.4): a setpoint, and a single with neither an `on` nor an `off` list.
[[nodiscard]] constexpr bool sends_converted_value(
    const CompiledOutput& output) noexcept {
    return output.kind == OutputKind::SETPOINT ||
           (output.kind == OutputKind::SINGLE && output.on.size == 0 &&
            output.off.size == 0);
}

// The value `output`'s target tag shows with its line at `high` (D-411): the
// one whose order would set that level. A single's (BOOL) and a double's
// (INT64); nothing for any other kind, whose orders set no lasting level.
SCADA_RT [[nodiscard]] std::optional<TagValue> value_at_level(
    const CompiledPoint& point, const CompiledOutput& output,
    bool high) noexcept;

[[nodiscard]] OrderChoice order_choice(const CompiledOutput& output,
                                       const TagValue& requested,
                                       const RawValue& converted) noexcept;

// The order a request of `value` on `output` (its target `point`) would
// send, as checks 4 and the order choice compute it: one of the kind's
// values (`on_only` refuses off), converted with `write_rules` and
// to_raw_value when the output sends a converted value, then
// `order_choice`. Nothing when the value is refused or the chosen list is
// empty. Limits and the rate are not applied: the compile uses it for
// `safe_state` and `limits.release` (DI 8.13; the committee on the 8a-2c
// plan), which are configuration, not requests.
[[nodiscard]] std::optional<OrderChoice> fixed_order(
    const CompiledPoint& point, const CompiledOutput& output,
    const TagValue& value) noexcept;

// What the target's tag shows after an OK write of a request of `value` on
// `output` (8.10; the command thread's Q5): the value the device holds for
// a setpoint (8.4, the converted value's `written`), the requested value
// otherwise. Nothing when a setpoint's value cannot be converted. The
// fail-safe data uses it so that a safe write and an order of the same
// value show the same (D-272).
[[nodiscard]] std::optional<TagValue> shown_value(
    const CompiledPoint& point, const CompiledOutput& output,
    const TagValue& value) noexcept;

// The list of `output` that `list` names is not empty.
[[nodiscard]] bool has_list(const CompiledOutput& output,
                            OrderList list) noexcept;

// R-22 (DI 8.13, interim until phase 5 and 6 carry out 8.12 and 8.13): an
// output whose `on_shutdown` or `on_generation_change` is not `hold`, or
// that has a `refresh`, refuses DIRECT, SELECT and OPERATE at check 3 with
// REJECTED NOT_SUPPORTED. An output whose fail-safe data is not compiled
// refuses them too (fail closed). For a local output (`CompiledOutput::
// local`) the scan engine carries out its actions (8.13; D-272, D-254,
// D-274), so only a `refresh` and an action not compiled still hold it.
[[nodiscard]] constexpr bool commands_held_by_r22(
    const CompiledOutput& output) noexcept {
    const OutputFailSafe& fail_safe = output.fail_safe;
    if (output.local) {
        return fail_safe.on_shutdown == FailSafeAction::NOT_COMPILED ||
               fail_safe.on_control_loss == FailSafeAction::NOT_COMPILED ||
               fail_safe.on_generation_change == FailSafeAction::NOT_COMPILED ||
               fail_safe.refresh_ns > 0;
    }
    return fail_safe.on_shutdown != FailSafeAction::HOLD ||
           fail_safe.on_generation_change != FailSafeAction::HOLD ||
           fail_safe.refresh_ns > 0;
}

// Check 3's refusal of DIRECT, SELECT and OPERATE (DI 8.2, 0.15): R-22, or
// an output its protocol cannot write yet (`CompiledOutput::held`; D-258),
// told only by whether the reason is empty. Such an output is never
// written, by a command or by a fail-safe action.
[[nodiscard]] constexpr bool commands_held(
    const CompiledOutput& output) noexcept {
    return !output.held.empty() || commands_held_by_r22(output);
}

}  // namespace scada::driver

#endif  // SCADA_DRIVER_COMMAND_CHECK_H
