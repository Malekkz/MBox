#include "scada/driver/command_check.h"

#include "scada/common/large_allocator.h"
#include "scada/driver/compiled.h"
#include "scada/driver/failure.h"
#include "scada/driver/identity.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/selection.h"
#include "scada/driver/tag_value.h"
#include "scada/driver/write_conversion.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace scada::driver {

namespace {

static_assert(REFUSES_SERVICE ==
                  static_cast<std::uint16_t>(Reason::REJECTED_MODE),
              "2.2's refusal of service is the 8.8 reason REJECTED_MODE");

constexpr std::uint32_t RAW_MAX = 0xFFFF;
constexpr int REASON_SHIFT = 16;
constexpr std::int64_t DAY_NS = 86'400'000'000'000;
constexpr double NS_PER_S = 1e9;

constexpr Answer rejected(Reason reason) noexcept {
    return Answer{.status = SCADA_RESULT_REJECTED, .reason = reason};
}

CheckOutcome answer(Answer given) noexcept {
    return CheckOutcome{.order = false, .answer = given};
}

// The request's value as a value of `type`; nothing when its value type is
// another (check 4: "of the tag's type").
std::optional<TagValue> request_value(const scada_write_request& request,
                                      tag::TagType type) noexcept {
    if (request.value_type != static_cast<std::uint8_t>(type)) {
        return std::nullopt;
    }
    switch (type) {
        case tag::TagType::BOOL:
            return bool_value(request.value != 0);
        case tag::TagType::INT64:
            return int64_value(std::bit_cast<std::int64_t>(request.value));
        case tag::TagType::UINT64:
            return uint64_value(request.value);
        case tag::TagType::FLOAT64:
            return float64_value(std::bit_cast<double>(request.value));
        case tag::TagType::STRING:
            break;
    }
    return std::nullopt;
}

// `value` >= `bound` and `value` <= `bound`, exactly (compare_values): an
// INT64 or UINT64 value or bound is never rounded to a double. A NaN bound,
// or a bound of another kind (a BOOL against a number), orders with nothing
// and refuses the value (fail closed).
bool at_least(const TagValue& value, const TagValue& bound) noexcept {
    const ValueOrder order = compare_values(value, bound);
    return order == ValueOrder::GREATER || order == ValueOrder::EQUAL;
}

bool at_most(const TagValue& value, const TagValue& bound) noexcept {
    const ValueOrder order = compare_values(value, bound);
    return order == ValueOrder::LESS || order == ValueOrder::EQUAL;
}

bool within_limits(const TagValue& value, const OutputLimits& limits) noexcept {
    if ((limits.min && !at_least(value, *limits.min)) ||
        (limits.max && !at_most(value, *limits.max))) {
        return false;
    }
    if (limits.ranges.empty()) {
        return true;
    }
    return std::any_of(limits.ranges.begin(), limits.ranges.end(),
                       [&](const ValueRange& range) {
                           return at_least(value, range.lo) &&
                                  at_most(value, range.hi);
                       });
}

// A tag value as read, as a value of `type`, for the rate's first-write
// reference; nothing when it is of another type or not GOOD with no flag
// but LOCAL_TIME (#197; TIME_UNCERTAIN fails, ruling c59, D-362).
std::optional<TagValue> good_value(const TagReading& reading,
                                   tag::TagType type) noexcept {
    if (reading.code != SCADA_OK ||
        reading.value.type != static_cast<std::uint8_t>(type) ||
        reading.value.quality != SCADA_QUALITY_GOOD ||
        reference_flags(reading.value.quality_flags) != 0) {
        return std::nullopt;
    }
    switch (type) {
        case tag::TagType::INT64:
            return int64_value(
                std::bit_cast<std::int64_t>(reading.value.value));
        case tag::TagType::UINT64:
            return uint64_value(reading.value.value);
        case tag::TagType::FLOAT64:
            return float64_value(std::bit_cast<double>(reading.value.value));
        case tag::TagType::BOOL:
        case tag::TagType::STRING:
            break;
    }
    return std::nullopt;
}

// |`to` - `from`| of two numbers of one type: exact for integers (the
// difference of two INT64 or two UINT64 always fits a UINT64), a double
// for FLOAT64. Nothing for any other pair.
std::optional<TagValue> step_size(const TagValue& before,
                                  const TagValue& after) noexcept {
    if (before.type != after.type) {
        return std::nullopt;
    }
    switch (after.type) {
        case tag::TagType::INT64: {
            const auto high =
                static_cast<std::uint64_t>(std::max(before.i, after.i));
            const auto low =
                static_cast<std::uint64_t>(std::min(before.i, after.i));
            return uint64_value(high - low);  // modulo 2^64: exact
        }
        case tag::TagType::UINT64:
            return uint64_value(std::max(before.u, after.u) -
                                std::min(before.u, after.u));
        case tag::TagType::FLOAT64:
            return float64_value(std::fabs(after.f - before.f));
        case tag::TagType::BOOL:
        case tag::TagType::STRING:
            break;
    }
    return std::nullopt;
}

// `limits.rate` for AUTO and REMOTE (the lead's interim ruling, D-150):
// |new - reference| <= rate * max(elapsed, 0). The reference is the last
// value accepted since the start; with none, the target tag's value if
// GOOD, with 1 s elapsed, and otherwise the request is refused. A step
// too large is refused, never spread out.
bool rate_allows(const TagValue& value, double rate, const CheckTarget& target,
                 CommandReads& reads, std::int64_t now_ns) noexcept {
    const CompiledOutput& output = *target.output;
    TagValue reference{};
    double elapsed_s = 1.0;
    if (target.accepted != nullptr) {
        reference = target.accepted->value;
        const std::int64_t elapsed_ns = now_ns > target.accepted->at_ns
                                            ? now_ns - target.accepted->at_ns
                                            : 0;
        elapsed_s = static_cast<double>(elapsed_ns) / NS_PER_S;
    } else {
        const std::optional<TagValue> current =
            good_value(reads.target(output), target.point->rules.tag_type);
        if (!current) {
            return false;
        }
        reference = *current;
    }
    const std::optional<TagValue> step = step_size(reference, value);
    if (!step) {
        return false;
    }
    // NaN, a negative rate or an infinite step order with nothing or above:
    // refused.
    return at_most(*step, float64_value(rate * elapsed_s));
}

// One of the kind's values (8.3), "off" refused for `on_only`.
bool kind_allows(const TagValue& value, const CompiledOutput& output) noexcept {
    switch (output.kind) {
        case OutputKind::SINGLE:
            return value.type == tag::TagType::BOOL &&
                   (value.b || !output.on_only);
        case OutputKind::DOUBLE:
            // 1 open (off), 2 closed (on); 0 and 3 refused.
            return value.type == tag::TagType::INT64 &&
                   (value.i == DOUBLE_CLOSED ||
                    (value.i == DOUBLE_OPEN && !output.on_only));
        case OutputKind::SETPOINT:
            return true;
        case OutputKind::STEP:
            return value.type == tag::TagType::INT64 &&
                   (value.i == 1 || value.i == -1);
        case OutputKind::PULSE:
        case OutputKind::TRIGGER:
            return value.type == tag::TagType::BOOL && value.b;
    }
    return false;
}

// Check 4: of the tag's type, finite, one of the kind's values, within the
// limits and, for AUTO and REMOTE, the rate, convertible to raw (a
// setpoint; the other kinds are sent by their encodings, 8.3, 8.5).
bool valid_value(const scada_write_request& request, const CheckTarget& target,
                 CommandReads& reads, std::int64_t now_ns,
                 CheckOutcome& outcome) noexcept {
    const CompiledPoint& point = *target.point;
    const CompiledOutput& output = *target.output;
    const std::optional<TagValue> value =
        request_value(request, point.rules.tag_type);
    if (!value) {
        return false;
    }
    if (value->type == tag::TagType::FLOAT64 && !std::isfinite(value->f)) {
        return false;  // before any limit is compared (8.2)
    }
    if (!kind_allows(*value, output) || !within_limits(*value, output.limits)) {
        return false;
    }
    const bool rated = request.source == SCADA_SOURCE_AUTO ||
                       request.source == SCADA_SOURCE_REMOTE;
    if (rated && output.limits.rate.has_value() &&
        !rate_allows(*value, output.limits.rate.value_or(0.0), target, reads,
                     now_ns)) {
        return false;
    }
    outcome.requested = *value;
    if (!sends_converted_value(output)) {
        return true;
    }
    // The target's raw value (8.4): a setpoint's scaled value, or a
    // single's state with the point's `invert` applied and in the point's
    // raw width (CS 4.7: invert applies on write; a register is written
    // whole, never as one bit).
    const std::optional<WriteValue> raw =
        to_raw_value(write_rules(point, output), *value);
    if (!raw) {
        return false;
    }
    outcome.value = *raw;
    return true;
}

// Check 3: the operation against the output's control model.
bool allowed_operation(const scada_write_request& request,
                       const CompiledOutput& output) noexcept {
    switch (request.operation) {
        case SCADA_OP_SELECT:
        case SCADA_OP_OPERATE:
        case SCADA_OP_CANCEL:
            return output.model == ControlModel::SBO;
        case SCADA_OP_DIRECT:
            return request.source != SCADA_SOURCE_OPERATOR ||
                   output.model == ControlModel::DIRECT;
        default:
            return false;
    }
}

}  // namespace

bool mode_reads_auto(const TagReading& mode) noexcept {
    if (mode.code != SCADA_OK || mode.value.type != SCADA_TYPE_INT64) {
        return false;
    }
    const auto stored = std::bit_cast<std::int64_t>(mode.value.value);
    const std::uint16_t flags = authority_flags(mode.value.quality_flags);
    const bool good = mode.value.quality == SCADA_QUALITY_GOOD && flags == 0;
    // While `scada-cmd` is down its stored mode cannot change: BAD with
    // OWNER_DOWN as the only flag and a stored AUTO is AUTO.
    const bool owner_down = mode.value.quality == SCADA_QUALITY_BAD &&
                            flags == SCADA_FLAG_OWNER_DOWN;
    return (good || owner_down) &&
           stored == static_cast<std::int64_t>(OutputMode::AUTO);
}

namespace {

// Check 5 (D-92; ruling O-2): the mode tag read at the check. Any read that
// is not SCADA_OK, a value that is not 1, 2 or 3, NOT_INIT, or any other
// flag fails it for every source (fail closed). LOCAL_TIME and
// TIME_UNCERTAIN describe the timestamp, not the value, and are ignored,
// in O-2's case too (#197; ruling c59, D-362).
bool mode_allows(std::uint8_t source, const TagReading& mode) noexcept {
    if (mode.code != SCADA_OK || mode.value.type != SCADA_TYPE_INT64) {
        return false;
    }
    const auto stored = std::bit_cast<std::int64_t>(mode.value.value);
    const std::uint16_t flags = authority_flags(mode.value.quality_flags);
    const bool good = mode.value.quality == SCADA_QUALITY_GOOD && flags == 0;
    switch (source) {
        case SCADA_SOURCE_OPERATOR:
            return good &&
                   stored == static_cast<std::int64_t>(OutputMode::MANUAL);
        case SCADA_SOURCE_REMOTE:
            return good &&
                   stored == static_cast<std::int64_t>(OutputMode::REMOTE);
        case SCADA_SOURCE_AUTO:
            return mode_reads_auto(mode);
        default:
            return false;
    }
}

// Check 6 (ruling R-16): the panel input GOOD with no flag but LOCAL_TIME
// or TIME_UNCERTAIN (#197; ruling c59, D-362) and not `active` (the value it
// reads in local, CS 7.1 `local_panel.active`); anything else blocks AUTO.
bool panel_allows(const TagReading& panel, bool active) noexcept {
    return panel.code == SCADA_OK && panel.value.type == SCADA_TYPE_BOOL &&
           panel.value.quality == SCADA_QUALITY_GOOD &&
           authority_flags(panel.value.quality_flags) == 0 &&
           panel.value.value <= 1 &&  // neither state: unknown, so closed
           (panel.value.value != 0) != active;
}

}  // namespace

bool auto_allowed(const CompiledOutput& output, CommandReads& reads) noexcept {
    return !output.local_blocks_auto ||
           panel_allows(reads.panel(output), output.panel_active);
}

bool auto_allowed_by(const CompiledOutput& output,
                     const TagReading& panel) noexcept {
    return !output.local_blocks_auto ||
           panel_allows(panel, output.panel_active);
}

namespace {

// Check 8 (3.5; R-12): the device's state. A device in INITIALISING or
// MISMATCH takes no write, fail-safe writes included, until its identity
// check passes (the owner's decision, D-147). CONNECTING passes: the worker
// answers it at check 11.
std::optional<Answer> refused_by_state(DeviceStatus state,
                                       bool read_now) noexcept {
    switch (state) {
        case DeviceStatus::DISABLED:
        case DeviceStatus::MISMATCH:
            return rejected(Reason::CONFIG_MISMATCH);
        case DeviceStatus::DEMOTED:
        case DeviceStatus::REFUSING:
            if (read_now) {
                // A probe instead (8.14); for REFUSING, the owner's ruling
                // on #364 (DI 0.19, D-278).
                return std::nullopt;
            }
            return rejected(Reason::DEVICE_UNAVAILABLE);
        case DeviceStatus::INITIALISING:
            return rejected(Reason::DEVICE_UNAVAILABLE);
        case DeviceStatus::CONNECTING:
        case DeviceStatus::RUNNING:
            return std::nullopt;
    }
    return rejected(Reason::DEVICE_UNAVAILABLE);
}

CheckOutcome check_read_now(const CheckTarget& target) noexcept {
    // Check 2: a point of this driver.
    if (target.device == nullptr || target.point == nullptr) {
        return answer(rejected(Reason::UNKNOWN_TARGET));
    }
    const LargeVector<CompiledPoint>& points = target.device->points;
    const auto found = std::find_if(points.begin(), points.end(),
                                    [&target](const CompiledPoint& point) {
                                        return &point == target.point;
                                    });
    if (found == points.end()) {
        return answer(rejected(Reason::UNKNOWN_TARGET));
    }
    // One a READ_NOW can read (8.14; the committee on 6b-3, Q1, B1, B2;
    // D-183): not wo, and read by a planned request with neither a side
    // effect nor an exclusive range, outside every chain, found at the
    // start. A point in no poll group with such a request is read too
    // (D-147).
    if (target.point->access == Access::WO || !target.read_now.has_value()) {
        return answer(rejected(Reason::NOT_SUPPORTED));
    }
    if (const std::optional<Answer> refused =
            refused_by_state(target.state, true)) {
        return answer(*refused);
    }
    return CheckOutcome{.order = true};
}

}  // namespace

std::int32_t protocol_error(Reason reason, std::uint32_t raw) noexcept {
    const std::uint32_t low = std::min(raw, RAW_MAX);
    return static_cast<std::int32_t>(
        (static_cast<std::uint32_t>(reason) << REASON_SHIFT) | low);
}

WriteLimiter::WriteLimiter(WriteLimits limits)
    : limits_(limits),
      // Unreachable from a validated tree (CS 4.7: 0 to 100,000; D-363):
      // kept as defence in depth, and tested directly.
      refuse_all_(limits.max_per_day > MAX_WRITES_PER_DAY),
      times_(refuse_all_ ? 0 : static_cast<std::size_t>(limits.max_per_day)) {
    // At most `max_per_day` reservations, or one under `min_interval`
    // alone; none without limits.
    if (!refuse_all_ &&
        (limits.min_interval_ns > 0 || limits.max_per_day > 0)) {
        reserved_.reserve(std::max<std::size_t>(times_.size(), 1));
    }
}

std::size_t WriteLimiter::live(std::int64_t now_ns) const noexcept {
    return static_cast<std::size_t>(
        std::count_if(reserved_.begin(), reserved_.end(),
                      [&](std::int64_t expiry) { return expiry > now_ns; }));
}

void WriteLimiter::drop(std::int64_t expiry_ns) noexcept {
    const auto found = std::find(reserved_.begin(), reserved_.end(), expiry_ns);
    if (found != reserved_.end()) {
        *found = reserved_.back();
        reserved_.pop_back();
    }
}

std::size_t WriteLimiter::in_day(std::int64_t now_ns) const noexcept {
    // The ring holds `counted_` times in the order they were counted, the
    // oldest at `first`; the first within 24 h of `now_ns` ends the old.
    const std::size_t size = times_.size();
    const std::size_t first = (next_ + size - counted_) % size;
    std::size_t low = 0;
    std::size_t high = counted_;
    while (low < high) {
        const std::size_t middle = low + ((high - low) / 2);
        if (now_ns - times_[(first + middle) % size] >= DAY_NS) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return counted_ - low;
}

bool WriteLimiter::allows(std::int64_t now_ns) const noexcept {
    if (refuse_all_) {
        return false;
    }
    const std::size_t reserved = live(now_ns);
    if (limits_.min_interval_ns > 0 &&
        (reserved > 0 ||
         (any_ && now_ns - last_ns_ < limits_.min_interval_ns))) {
        return false;
    }
    if (limits_.max_per_day == 0) {
        return true;
    }
    return in_day(now_ns) + reserved < times_.size();
}

bool WriteLimiter::spent_for_day(std::int64_t now_ns) const noexcept {
    if (refuse_all_) {
        return true;
    }
    return limits_.max_per_day > 0 && in_day(now_ns) >= times_.size();
}

bool WriteLimiter::reserve(std::int64_t now_ns,
                           std::int64_t expiry_ns) noexcept {
    // Expired reservations end here (F1): their writes may not be sent.
    std::erase_if(reserved_,
                  [&](std::int64_t expiry) { return expiry <= now_ns; });
    if (!allows(now_ns)) {
        return false;
    }
    if (reserved_.capacity() == 0) {
        return true;  // no limits: nothing to hold
    }
    if (reserved_.size() == reserved_.capacity()) {
        // A guard: the limits above keep it below its capacity, so no test
        // reaches it; it keeps push_back from ever allocating.
        return false;
    }
    reserved_.push_back(expiry_ns);
    return true;
}

void WriteLimiter::release(std::int64_t expiry_ns) noexcept {
    drop(expiry_ns);
}

void WriteLimiter::take_history(const WriteLimiter& old) noexcept {
    // The latest writes, in the order they were counted, oldest first, so
    // that the window's search holds.
    const std::size_t kept = std::min(old.counted_, times_.size());
    next_ = 0;
    counted_ = 0;
    if (kept > 0) {
        const std::size_t old_size = old.times_.size();
        const std::size_t first =
            (old.next_ + old_size - old.counted_) % old_size;
        for (std::size_t index = old.counted_ - kept; index < old.counted_;
             ++index) {
            times_[counted_] = old.times_[(first + index) % old_size];
            ++counted_;
        }
        next_ = counted_ % times_.size();
    }
    any_ = old.any_;
    last_ns_ = old.last_ns_;
    // The reservations of the orders still in flight, as far as there is
    // room: one left out is counted at its commit all the same (F2), and
    // its release finds nothing.
    reserved_.clear();
    for (const std::int64_t expiry : old.reserved_) {
        if (reserved_.size() == reserved_.capacity()) {
            break;
        }
        reserved_.push_back(expiry);
    }
}

void WriteLimiter::commit(std::int64_t sent_ns,
                          std::int64_t expiry_ns) noexcept {
    // A write that was sent is a fact: it is counted, reserved or not (F2).
    drop(expiry_ns);
    // Kept in order, so that the window's search holds.
    const std::int64_t counted_at =
        any_ ? std::max(sent_ns, last_ns_) : sent_ns;
    any_ = true;
    last_ns_ = counted_at;
    if (times_.empty()) {
        return;
    }
    times_[next_] = counted_at;
    next_ = (next_ + 1) % times_.size();
    counted_ = std::min(counted_ + 1, times_.size());
}

namespace {

// Checks 3 to 9 of a write, SELECT, OPERATE or CANCEL whose check 7 is
// `verdict`.
CheckOutcome check_write(const scada_write_request& request,
                         const CheckTarget& target, CommandReads& reads,
                         std::int64_t now_ns,
                         const SelectionVerdict& verdict) noexcept {
    const CompiledOutput& output = *target.output;
    // 3: the operation against the kind and control model, then R-22 and
    // the protocol's hold: no write and no selection on an output whose
    // fail-safe or refresh is not carried out yet, or that its protocol
    // cannot write yet; CANCEL follows its own rules.
    if (!allowed_operation(request, output)) {
        return answer(rejected(Reason::WRONG_CONTROL_MODEL));
    }
    if (request.operation != SCADA_OP_CANCEL && commands_held(output)) {
        return answer(rejected(Reason::NOT_SUPPORTED));
    }
    // 4: the value (a CANCEL carries none).
    CheckOutcome order{.order = true};
    if (request.operation != SCADA_OP_CANCEL &&
        !valid_value(request, target, reads, now_ns, order)) {
        return answer(rejected(Reason::INVALID_VALUE));
    }
    // 5: source against mode.
    if (!mode_allows(request.source, reads.mode(output))) {
        return answer(Answer{.status = SCADA_RESULT_NOT_AUTHORISED});
    }
    // 6: AUTO against the area's local panel.
    if (request.source == SCADA_SOURCE_AUTO && !auto_allowed(output, reads)) {
        return answer(Answer{.status = SCADA_RESULT_NOT_AUTHORISED,
                             .reason = Reason::LOCAL_AUTHORITY});
    }
    // 7: selections (8.6, rules 1, 2, 4 and 6).
    if (verdict.answer) {
        return answer(*verdict.answer);
    }
    const bool select = request.operation == SCADA_OP_SELECT;
    if (select && target.writes_pending) {
        // A write of the output is queued or in flight: the operator would
        // select against a value about to change (B2).
        return answer(rejected(Reason::BUSY));
    }
    // 8: the device's state.
    if (const std::optional<Answer> refused =
            refused_by_state(target.state, false)) {
        return answer(*refused);
    }
    if (select && target.state != DeviceStatus::RUNNING) {
        // A selection is made against a device that answers: one not
        // connected (CONNECTING) would be made against an epoch about to
        // move (the review of PR 229).
        return answer(rejected(Reason::COMM_FAIL));
    }
    // 9: the point's write limits. An order reserves its write; a SELECT
    // only looks, and its OPERATE reserves (Q1). A point with limits and no
    // limiter refuses (fail closed).
    const WriteLimits& limits = target.point->write_limits;
    const bool limited = limits.min_interval_ns > 0 || limits.max_per_day > 0;
    bool refused = limited;
    if (target.limiter != nullptr) {
        refused =
            select ? !target.limiter->allows(now_ns)
                   : !target.limiter->reserve(now_ns, request.expiry_mono_ns);
    }
    if (refused) {
        return answer(rejected(Reason::RATE_LIMITED));
    }
    if (select) {
        // The gateway select: no device I/O (8.6).
        CheckOutcome selected = answer(Answer{.status = SCADA_RESULT_OK});
        selected.select = true;
        return selected;
    }
    return order;
}

}  // namespace

CheckOutcome check_request(const scada_write_request& request,
                           const CheckTarget& target, CommandReads& reads,
                           std::int64_t now_ns) noexcept {
    if (request.operation == SCADA_OP_READ_NOW) {
        return check_read_now(target);
    }
    // 2: a point of this driver with an output.
    if (target.device == nullptr || target.point == nullptr ||
        target.output == nullptr) {
        return answer(rejected(Reason::UNKNOWN_TARGET));
    }
    // Check 7 is decided first, so that a request that names the live
    // selection ends it whatever the answer, a refusal at checks 3 to 6
    // included (8.6, rule 3; the committee on slice 7, Q2).
    const SelectionVerdict verdict = selection_rule(request, target.selection);
    CheckOutcome outcome = check_write(request, target, reads, now_ns, verdict);
    outcome.ends_selection = verdict.names;
    return outcome;
}

SCADA_RT std::optional<TagValue> value_at_level(const CompiledPoint& point,
                                                const CompiledOutput& output,
                                                bool high) noexcept {
    if (output.kind == OutputKind::SINGLE &&
        point.rules.tag_type == tag::TagType::BOOL) {
        // As order_choice: its lists take no `invert`, a converted value does.
        return bool_value(
            sends_converted_value(output) ? high != point.rules.invert : high);
    }
    if (output.kind == OutputKind::DOUBLE &&
        point.rules.tag_type == tag::TagType::INT64) {
        return int64_value(high ? DOUBLE_CLOSED : DOUBLE_OPEN);
    }
    return std::nullopt;  // no order of it only sets a level
}

OrderChoice order_choice(const CompiledOutput& output,
                         const TagValue& requested,
                         const RawValue& converted) noexcept {
    const bool on_value =
        requested.type == tag::TagType::BOOL
            ? requested.b
            : requested.i ==
                  (output.kind == OutputKind::DOUBLE ? DOUBLE_CLOSED : 1);
    switch (output.kind) {
        case OutputKind::SETPOINT:
            return OrderChoice{.list = OrderList::VALUE,
                               .pattern = converted.pattern,
                               .width = converted.width};
        case OutputKind::SINGLE:
            if (sends_converted_value(output)) {
                return OrderChoice{.list = OrderList::VALUE,
                                   .pattern = converted.pattern,
                                   .width = converted.width};
            }
            break;
        case OutputKind::DOUBLE:
        case OutputKind::STEP:
            break;
        case OutputKind::PULSE:
        case OutputKind::TRIGGER:
            return OrderChoice{.list = OrderList::ON};
    }
    return OrderChoice{.list = on_value ? OrderList::ON : OrderList::OFF};
}

bool has_list(const CompiledOutput& output, OrderList list) noexcept {
    switch (list) {
        case OrderList::VALUE:
            return output.value.size > 0;
        case OrderList::ON:
            return output.on.size > 0;
        case OrderList::OFF:
            return output.off.size > 0;
    }
    return false;
}

std::optional<OrderChoice> fixed_order(const CompiledPoint& point,
                                       const CompiledOutput& output,
                                       const TagValue& value) noexcept {
    if (value.type != point.rules.tag_type || !kind_allows(value, output)) {
        return std::nullopt;
    }
    RawValue converted{};
    if (sends_converted_value(output)) {
        const std::optional<WriteValue> raw =
            to_raw_value(write_rules(point, output), value);
        if (!raw) {
            return std::nullopt;
        }
        converted = raw->raw;
    }
    const OrderChoice choice = order_choice(output, value, converted);
    if (!has_list(output, choice.list)) {
        return std::nullopt;
    }
    return choice;
}

std::optional<TagValue> shown_value(const CompiledPoint& point,
                                    const CompiledOutput& output,
                                    const TagValue& value) noexcept {
    if (output.kind != OutputKind::SETPOINT) {
        return value;
    }
    const std::optional<WriteValue> raw =
        to_raw_value(write_rules(point, output), value);
    if (!raw) {
        return std::nullopt;
    }
    return raw->written;
}

WriteRules write_rules(const CompiledPoint& point,
                       const CompiledOutput& output) noexcept {
    return WriteRules{
        .tag_type = point.rules.tag_type,
        .raw_kind =
            output.write_type ? output.write_type->kind : point.rules.raw_kind,
        .raw_width =
            output.write_type ? output.write_type->width : output.raw_width,
        .invert = point.rules.invert,
        .scale = point.rules.scale ? &*point.rules.scale : nullptr,
        .enum_codes = point.rules.enum_codes,
        .has_enum = point.rules.has_enum,
    };
}

}  // namespace scada::driver
