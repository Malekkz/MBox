#ifndef SCADA_DRIVER_SRC_COMMAND_CORE_H
#define SCADA_DRIVER_SRC_COMMAND_CORE_H

// The command thread's logic (driver interface contract 2.4, 8.1, 8.2, 8.8,
// 8.9; decisions D-150, D-151), apart from its queues and its wait, so that
// a unit test drives it with fakes. Review by a person: command handling.
//
// A request taken from a `cmd` queue is resolved by its tag handle and runs
// the checks 2 to 9 (`check_request`) and 10 (room in the channel's order
// ring). A request that fails one is answered at once; one that passes is
// an order to the channel's worker. The worker's outcome ends it: the write
// limits' reservation is released when nothing was sent and counted when a
// first byte was, the rate's reference is kept or reset, and the result is
// posted. Every order ends in exactly one release or commit (D-150).
//
// A result its queue refuses as full is posted again at each wake until its
// request's expiry, then counted in `answers_dropped` (8.8); any other
// refusal is counted at once.
//
// One thread uses a CommandCore, the command thread; `answers_dropped` may
// be read from any.

#include "command_link.h"
#include "fail_safe_budget.h"
#include "scada/common/large_allocator.h"
#include "scada/driver/carry_types.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::driver::detail {

// The stamp of the orders of the generation numbered `generation` (TD 2,
// `scada_status.generation`): the number itself, never 0, which no running
// generation has, and nothing for 0 or a number past UINT32_MAX, which
// the start refuses (the lead's ruling on slice 9, Q4; D-213).
[[nodiscard]] std::optional<std::uint32_t> order_generation(
    std::uint64_t generation) noexcept;

// A channel whose `max_pending_writes` a reload raised above its link's
// capacity, which check 10 keeps until the next generation change (the
// lead's Q1 on 10b-2; D-214, D-217).
struct CappedPendingWrites {
    std::size_t channel = 0;
    std::size_t wanted = 0;    // `max_pending_writes`
    std::size_t capacity = 0;  // the link's
};

// The channels of `config` (with one link each, in its order) whose
// `max_pending_writes` is above their link's capacity: for the reload's
// one log record. Main thread; allocates.
[[nodiscard]] std::vector<CappedPendingWrites> capped_pending_writes(
    const CompiledConfig& config, std::span<OrderLink* const> links);

// What a tag handle names: a point of a device of a channel, by index, and
// the output that has it as its target, if any.
struct TargetRef {
    std::uint32_t channel = 0;
    std::uint32_t device = 0;
    std::uint32_t point = 0;
    std::uint32_t output = NO_OUTPUT;
    // The request a READ_NOW of the point sends, set by `add_target` at the
    // start (PR 219 S10).
    // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::optional<std::uint32_t> read_now{};
    // A point the scan of local I/O reads every cycle (13.2): it has no
    // poll plan, and a READ_NOW of it waits for the next read (D-335).
    bool scanned = false;
};

// Where results go: the `result` queue of a source.
class ResultPort {
public:
    ResultPort() = default;
    virtual ~ResultPort() = default;
    ResultPort(const ResultPort&) = delete;
    ResultPort& operator=(const ResultPort&) = delete;
    ResultPort(ResultPort&&) = delete;
    ResultPort& operator=(ResultPort&&) = delete;

    // Posts `result` to the result queue of `source` (an index into the
    // sources); the library's return code (`scada_queue_post`).
    [[nodiscard]] virtual int post(
        std::size_t source, const scada_write_result& result) noexcept = 0;
};

// Where the ends of selections nobody asked to end go (the committee on
// slice 7, Q6): one call per selection ended by its timeout, a mode change,
// its mode's owner down, a device restart or a reload; never for its
// OPERATE or CANCEL. The command thread logs them, rate-limited, without
// the user. `output` indexes all outputs, in the order of the channels and
// devices.
class SelectionLog {
public:
    SelectionLog() = default;
    SelectionLog(const SelectionLog&) = delete;
    SelectionLog& operator=(const SelectionLog&) = delete;
    SelectionLog(SelectionLog&&) = delete;
    SelectionLog& operator=(SelectionLog&&) = delete;
    virtual ~SelectionLog() = default;

    virtual void selection_ended(std::size_t output,
                                 const CompiledOutput& compiled,
                                 SelectionEnd why,
                                 std::int64_t now_ns) noexcept = 0;
};

// The results held for a retry at once, at most (D-151): 32 B each and
// their source and expiry. More full queues than this at once lose the
// rest, counted in `answers_dropped`.
inline constexpr std::size_t RETRY_CAPACITY = 4096;

// The rate's reference of an output (D-150): the value last accepted, and
// what was seen with it, so that a change of the device or the mode, or a
// value written from outside, resets it to the first-write rule.
struct RateReference {
    AcceptedValue accepted{};
    // What the target reads when the device holds the write: the raw value
    // sent, read back through the point's scaling (`WriteValue::written`;
    // the request itself for a kind written by its encoding). The readback
    // is compared with it, not with the request (review NB1).
    TagValue expected{};
    std::uint64_t epoch = 0;      // the device's (DeviceView)
    std::uint64_t mode_bits = 0;  // the mode tag's value
    // A write of it may have executed (something of it was sent), its last
    // step sent at `outcome_ns` (CLOCK_MONOTONIC; the committee's Q4,
    // D-181), and no fresh readback has come since (reviews M3, NB1, NB2).
    // A readback is fresh when the target was updated after `outcome_ns`,
    // strictly: equal to `expected`
    // confirms, any other value is a change from outside. With none, the
    // mark ends at `unconfirmed_until_ns`, the fallback: the target's
    // `max_age` after the outcome, or with none its poll period plus
    // (retries + 1) time-outs of its device.
    bool unconfirmed = false;
    std::int64_t outcome_ns = 0;
    std::int64_t unconfirmed_until_ns = 0;
};

// True while an executed write of `reference` still waits for its
// readback at `now_ns`: marked, and the fallback not past. The fallback's
// own instant still waits (review NB2).
[[nodiscard]] inline bool awaiting_readback(const RateReference& reference,
                                            std::int64_t now_ns) noexcept {
    return reference.unconfirmed && now_ns <= reference.unconfirmed_until_ns;
}

// True when `target` was updated after the outcome of `reference`'s
// executed write (`update_mono_ns`, the tag library's CLOCK_MONOTONIC):
// a readback that can show the write (review NB2).
[[nodiscard]] inline bool fresh_readback(const RateReference& reference,
                                         const TagReading& target) noexcept {
    return target.value.update_mono_ns > reference.outcome_ns;
}

// True while `reference` still holds (D-151; the 6a-2 requirement of the
// PR 193 delta check): the device's epoch has not moved (no restart, no
// lost connection, no other change of its state), the mode tag reads the
// value it read then, and the target does not read GOOD with a value other
// than `reference.expected`. A target that is not GOOD says nothing of a
// change and keeps it. While `settling` (an order of the output in flight,
// or an executed write the target has not shown yet, within its bound),
// another GOOD value is a readback that has not caught up, not a change
// from outside, and keeps it too (reviews M3, NB1).
[[nodiscard]] bool reference_holds(const RateReference& reference,
                                   std::uint64_t epoch, const TagReading& mode,
                                   const TagReading& target, tag::TagType type,
                                   bool settling) noexcept;

// The tags one request's checks read (8.2), each read once and kept for
// the rest of the request: the checks, the reference's test and the
// reference stored all see the same reading (review S5).
class ReadOnce final : public CommandReads {
public:
    explicit ReadOnce(CommandReads& reads) noexcept : reads_(&reads) {}
    // A new request: nothing read yet.
    void forget() noexcept {
        mode_.read = false;
        panel_.read = false;
        target_.read = false;
    }
    TagReading mode(const CompiledOutput& output) noexcept override {
        return once(mode_, output, &CommandReads::mode);
    }
    TagReading panel(const CompiledOutput& output) noexcept override {
        return once(panel_, output, &CommandReads::panel);
    }
    TagReading target(const CompiledOutput& output) noexcept override {
        return once(target_, output, &CommandReads::target);
    }

private:
    struct Kept {
        bool read = false;
        TagReading reading{};
    };
    TagReading once(Kept& kept, const CompiledOutput& output,
                    TagReading (CommandReads::*read)(
                        const CompiledOutput&) noexcept) noexcept {
        if (!kept.read) {
            kept.reading = (reads_->*read)(output);
            kept.read = true;
        }
        return kept.reading;
    }

    CommandReads* reads_;
    Kept mode_;
    Kept panel_;
    Kept target_;
};

// The milliseconds to wait from `now_ns` until `due_ns` (both monotonic),
// rounded up so that a wake never comes before it (the committee on slice
// 7), and at most `cap_ms`; 0 when it is due.
[[nodiscard]] constexpr int wait_ms_until(std::int64_t due_ns,
                                          std::int64_t now_ns,
                                          int cap_ms) noexcept {
    constexpr std::int64_t MILLISECOND_NS = 1'000'000;
    if (due_ns <= now_ns) {
        return 0;
    }
    const std::int64_t left = due_ns - now_ns;
    const std::int64_t whole = left / MILLISECOND_NS;
    const std::int64_t millis = whole + (left % MILLISECOND_NS != 0 ? 1 : 0);
    return millis >= cap_ms ? cap_ms : static_cast<int>(millis);
}

class CommandCore {
public:
    // `config` and every link are borrowed; one link per channel, in the
    // order of `config.channels`, each with one view per device. Makes one
    // write limiter per point with `write_limits`, and the slots of the
    // orders in flight, the channels' capacities in all. May throw
    // std::bad_alloc.
    CommandCore(const CompiledConfig& config, std::span<OrderLink* const> links,
                CommandReads& reads, ResultPort& results);

    // Names the target of `handle`. Before the first `take`; allocates.
    void add_target(std::uint32_t handle, TargetRef target);

    // The number of the generation attached to (TD 2), stamped on every
    // order from now on; an outcome of another generation is dropped and
    // counted, never answered (DI 9.2 step 7; the lead's ruling on slice
    // 9, Q4; D-213). Before the first `take`; never 0 in a running driver.
    void set_generation(std::uint32_t generation) noexcept {
        generation_ = generation;
    }

    // The configuration's epoch (D-217), stamped on every order from now
    // on, so that a worker knows which configuration its indexes are of.
    void set_config_epoch(std::uint64_t epoch) noexcept {
        config_epoch_ = epoch;
    }
    [[nodiscard]] std::uint64_t config_epoch() const noexcept {
        return config_epoch_;
    }

    // At a reload (DI 12; D-217; review by a person): this core, built for
    // the new configuration over the same links and with its targets
    // added, takes `old`'s run-time state through `carry`, at `now_ns`
    // (monotonic; `wall_ns` the realtime clock). An order in flight whose
    // output ends or whose device starts again is claimed as at the stop
    // and, if no worker claimed it first, answered ABORTED NOT_STARTED with
    // nothing sent (the lead's B2); every other follows its names. A
    // selection ends with RELOAD when its output ends, or, on the authority
    // row, when it is AUTO and check 6 under the new entry refuses it
    // (R-23); the others stay. Rate references follow a kept output; write
    // limiters take their point's history; results held for a retry and
    // the counts are kept. `old` keeps nothing in flight afterwards. The
    // command thread, between requests; allocates nothing.
    void take_over(CommandCore& old, const CommandCarry& carry,
                   std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // The budgets of fail-safe writes (D-272), built for this core's
    // configuration and shared with the scan thread; borrowed, they must
    // outlive the core. Before the first `take`; null: none.
    void attach_fail_safe_budgets(FailSafeBudgets* budgets) noexcept {
        budgets_ = budgets;
    }

    // The command thread, once per loop (D-272; review by a person): every
    // use the scan thread posted is counted with its point's limiter (a
    // sent write, whatever its source, CS `write_limits`) or gives its
    // reservation back; then each WANTED slot is GRANTED with a
    // reservation, SPENT when the day's budget is spent, or left WANTED
    // until the limits allow one (`min_interval`, or a reservation of a
    // request). True while a slot is still WANTED, so that the thread looks
    // again soon: the scan thread asks only once. Allocates nothing.
    bool serve_fail_safe(std::int64_t now_ns) noexcept;
    // Tests only: called in serve_fail_safe between a slot's reservation
    // and its grant, so that a test can take the wish back there and see
    // the reservation released (the C++ review of PR 358). Unset in the
    // driver.
    void set_between_reserve_and_grant_for_test(
        std::function<void(std::uint32_t)> hook) noexcept {
        between_reserve_and_grant_ = std::move(hook);
    }

    // A request taken from the `cmd` queue of `source` at `now_ns`
    // (monotonic; `wall_ns` the realtime clock, for the result's time):
    // answered at once, or an order to its channel's worker.
    void take(std::size_t source, const scada_write_request& request,
              std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // A request taken while the generation retires (DI 9.2 step 1): it is
    // never dispatched, and is answered ABORTED NOT_STARTED, as the library
    // answers what is still queued (TD 9.5).
    void abort_retiring(std::size_t source, const scada_write_request& request,
                        std::int64_t wall_ns) noexcept;

    // Every outcome the workers posted: each ends its order, `now_ns` its
    // time (monotonic) for the bound of an executed write's readback.
    void collect(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // Posts again the results held for a retry; drops and counts those
    // whose request expired before `now_ns`.
    void retry(std::int64_t now_ns) noexcept;

    // The stop's first part (DI 10 steps 2 and 3; D-151, D-181): the
    // outcomes the workers posted already end their orders as `collect`
    // does; every order still queued is claimed for the stop, never sent,
    // and answered ABORTED NOT_STARTED (8.8; the request was taken and not
    // started, 9.2 step 2), its reservation released. An order a worker
    // claimed first is being executed: it stays in flight, and `collect`
    // answers its outcome, a full result queue retried until its expiry.
    // The command thread takes no request after it. Nothing waits.
    void stop_taking(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // The end of the stop, once the workers are stopped (or the stop's
    // budget is spent): `stop_taking`, then an order still in flight, whose
    // worker could not post its outcome in time, stays unanswered, as 9.3
    // allows, its reservation counted; then each result held for a retry
    // is posted once. Every post is made once: a refusal, FULL included,
    // is counted in `answers_dropped`. Nothing waits. An outcome after it
    // is ignored.
    void abandon(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // Orders the stop left unanswered: their worker did not post them in
    // time.
    [[nodiscard]] std::size_t unanswered() const noexcept {
        return unanswered_;
    }

    // Results posted since the last call (for `scada_tag_notify`); clears.
    [[nodiscard]] bool take_posted() noexcept {
        const bool posted = posted_;
        posted_ = false;
        return posted;
    }

    // Results lost (8.8). Any thread.
    [[nodiscard]] std::uint64_t answers_dropped() const noexcept {
        // Relaxed: a count for a tag, ordering nothing.
        return dropped_.load(std::memory_order_relaxed);
    }

    // Outcomes of another generation dropped (DI 9.2 step 7,
    // `stale_outcomes`). Any thread.
    [[nodiscard]] std::uint64_t stale_outcomes() const noexcept {
        // Relaxed: a count for a tag, ordering nothing.
        return stale_.load(std::memory_order_relaxed);
    }
    // Where the selections' unasked ends go; none: not logged.
    void set_selection_log(SelectionLog* log) noexcept { selection_log_ = log; }

    // Ends every selection whose timeout passed, whose output's mode tag
    // changed or whose device's epoch moved, as the next use would (8.6,
    // rule 3; Q4; B1), so that the end is logged when it happens. Reads the
    // mode tag of each live selection. Returns the time (monotonic) of the
    // next selection's timeout, or none.
    [[nodiscard]] std::optional<std::int64_t> sweep(
        std::int64_t now_ns) noexcept;

    // Ends every selection: a reload of the outputs or a generation change
    // (8.6, rule 3), which slices 8 and 9 bring.
    void clear_selections(std::int64_t now_ns) noexcept;

    // Selections made, and ended by each cause, since the start (Q6: counts,
    // no tag). Command thread.
    [[nodiscard]] std::uint64_t selections_made() const noexcept {
        return selections_made_;
    }
    [[nodiscard]] std::uint64_t selections_ended(
        SelectionEnd why) const noexcept {
        const auto index = static_cast<std::size_t>(why);
        return index < selection_ends_.size() ? selection_ends_[index] : 0;
    }

    // Results held for a retry, and orders waiting for their outcome.
    [[nodiscard]] std::size_t held() const noexcept { return retries_.size(); }
    [[nodiscard]] std::size_t in_flight() const noexcept {
        return slots_.size() - free_.size();
    }

private:
    // An order in flight: where its result goes, what it reserved, and
    // the output it writes: NO_OUTPUT for a READ_NOW, which writes none
    // and leaves the output's reference alone (review M2).
    struct Slot {
        bool used = false;
        std::size_t source = 0;
        std::uint64_t request_id = 0;
        std::uint64_t ticket = 0;  // its dispatch's (D-181)
        std::int64_t expiry_ns = 0;
        TargetRef target{};
        std::uint32_t output = NO_OUTPUT;
        // Its claim cell in its channel's link, and the cell's sequence.
        std::uint32_t cell = 0;
        std::uint64_t sequence = 0;
        WriteLimiter* limiter = nullptr;  // the reservation's, if any
    };
    // A request's target as resolved: what the checks take, its output
    // (null for none), and the device's epoch read with its state.
    struct Resolved {
        CheckTarget check{};
        const CompiledOutput* output = nullptr;
        std::uint64_t epoch = 0;
    };
    // No selection: the result answers no SELECT that made one.
    static constexpr std::size_t NO_SELECTION =
        std::numeric_limits<std::size_t>::max();
    struct Retry {
        std::size_t source = 0;
        std::int64_t expiry_ns = 0;
        scada_write_result result{};
        std::size_t selection = NO_SELECTION;  // the output the SELECT made
    };

    // Ends the selection `request` names (its OPERATE or CANCEL), and makes
    // the selection of a SELECT that passed; the output whose selection it
    // made, or NO_SELECTION.
    [[nodiscard]] std::size_t apply_selection(
        const scada_write_request& request, const TargetRef& target,
        const Resolved& resolved, const CheckOutcome& outcome,
        std::int64_t now_ns) noexcept;
    // Makes the selection of the SELECT `request` on `target`'s output,
    // resolved as `resolved`, at `now_ns` (8.6, gateway select).
    void select(const scada_write_request& request, const TargetRef& target,
                const Resolved& resolved, std::int64_t now_ns) noexcept;
    // Ends selection `output` (an index of all outputs) for `why`: counted,
    // and logged when nobody asked for it (Q6).
    void end_selection(std::size_t output, SelectionEnd why,
                       std::int64_t now_ns) noexcept;
    // The output of `index` among all outputs.
    [[nodiscard]] const CompiledOutput& output_of(
        std::size_t index) const noexcept;

    // The index of a point among all points, and of an output among all
    // outputs, in the order of the channels and devices.
    [[nodiscard]] std::size_t point_index(
        const TargetRef& target) const noexcept;
    // The limiter of a budget slot's target point, or null.
    [[nodiscard]] WriteLimiter* limiter_of(std::uint32_t slot) noexcept;
    // Every fail-safe use posted, counted or given back (serve, reload).
    void take_fail_safe_uses() noexcept;
    // At a reload: the grants `old` holds follow their outputs (D-272).
    void take_fail_safe_grants(const CommandCore& old,
                               const CommandCarry& carry) noexcept;
    [[nodiscard]] std::size_t output_index(
        const TargetRef& target) const noexcept;
    // The resolved target of a request at `now_ns`, with its reference
    // checked; reads through `once_`.
    [[nodiscard]] Resolved resolve(const TargetRef& target,
                                   std::int64_t now_ns) noexcept;
    // How long after its outcome an executed write of `target` waits for
    // a fresh readback at most (review NB2): the target's `max_age`, or
    // with none its poll period (0 for a point never polled) plus
    // (retries + 1) time-outs of its device, saturated.
    [[nodiscard]] std::int64_t readback_bound(
        const TargetRef& target) const noexcept;
    // `selection`: the output whose selection the answered SELECT made,
    // which ends when its OK cannot be posted (the review of PR 229).
    void answer(std::size_t source, std::uint64_t request_id,
                std::int64_t expiry_ns, const Answer& given,
                std::int64_t wall_ns,
                std::size_t selection = NO_SELECTION) noexcept;
    void post(std::size_t source, std::int64_t expiry_ns,
              const scada_write_result& result,
              std::size_t selection = NO_SELECTION) noexcept;
    // The OK of the SELECT `request_id` that made selection `output` was not
    // posted, and will not be: the selection ends, if it is still that one.
    void answer_lost(std::size_t output, std::uint64_t request_id) noexcept;
    void dropped() noexcept {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    // Hands the order of a request that passed checks 2 to 9 to its
    // worker (check 10), with a new dispatch ticket and the device's
    // `epoch` that check 8 read; false when its ring is full.
    // `output`: the one the order writes, NO_OUTPUT for none.
    [[nodiscard]] bool dispatch(std::size_t source,
                                const scada_write_request& request,
                                const TargetRef& target, std::uint32_t output,
                                std::uint64_t epoch,
                                const CheckOutcome& outcome,
                                WriteLimiter* limiter) noexcept;
    void end(const Outcome& outcome, std::int64_t now_ns,
             std::int64_t wall_ns) noexcept;
    // The order of `slot` is over at `now_ns`: one fewer in flight for its
    // output. A write of which something was `sent`, whatever its status,
    // may have executed: it marks the reference until a readback updated
    // after `last_sent_ns` or its fallback; one of which nothing was sent
    // resets it when nothing else holds it (D-151, reviews M3, NB1, NB2;
    // D-180, D-181).
    void settle(const Slot& slot, bool sent, std::int64_t last_sent_ns,
                std::int64_t now_ns) noexcept;
    // `take_over`'s parts: the write limiters, the orders in flight, the
    // outputs' state (references and selections), the results held.
    void take_limiters(const CommandCore& old,
                       const CommandCarry& carry) noexcept;
    void take_slots(CommandCore& old, const CommandCarry& carry,
                    std::int64_t wall_ns) noexcept;
    // Where `old`'s slot `was` (index `index`) goes in this core: `carried`
    // when the carry places its device here; `ends` when its order may not
    // run under this configuration (B2).
    struct CarriedSlot {
        Slot slot{};
        bool carried = false;
        bool ends = false;
    };
    [[nodiscard]] CarriedSlot carried_slot(const Slot& was, std::uint32_t index,
                                           const CommandCarry& carry) noexcept;
    // The free slots and each output's pending count, from the slots.
    void count_slots() noexcept;
    void take_outputs(CommandCore& old, const CommandCarry& carry,
                      std::int64_t now_ns) noexcept;
    // The index among this core's outputs of `old`'s output `index`, by
    // name; nothing when the carry has no place for it.
    [[nodiscard]] std::optional<std::size_t> carried_output(
        const CommandCore& old, const CommandCarry& carry,
        std::size_t index) const noexcept;

    const CompiledConfig* config_;
    std::vector<OrderLink*> links_;
    ReadOnce once_;  // over the reads given
    ResultPort* results_;
    std::unordered_map<std::uint32_t, TargetRef> targets_;
    // `read_now_requests` of each device a target names, built at the
    // start by `add_target`.
    std::map<std::pair<std::uint32_t, std::uint32_t>,
             LargeVector<std::uint32_t>>
        read_now_tables_;
    // Per channel, per device: where its points and outputs start.
    std::vector<std::vector<std::size_t>> first_point_;
    std::vector<std::vector<std::size_t>> first_output_;
    std::vector<std::optional<WriteLimiter>> limiters_;  // per point
    // The fail-safe budgets and the expiry of the next grant: each grant
    // has its own, counting down from the largest, so that its reservation
    // never lapses and is found again by it (D-272).
    FailSafeBudgets* budgets_ = nullptr;
    std::int64_t next_grant_ = std::numeric_limits<std::int64_t>::max();
    std::function<void(std::uint32_t)> between_reserve_and_grant_;
    std::vector<std::optional<RateReference>> references_;  // per output
    std::vector<std::uint32_t> pending_;  // per output: its orders in flight
    // Per output: its selection, and where it is (8.6). Sized at the start.
    std::vector<Selection> selections_;
    std::vector<TargetRef> output_targets_;
    SelectionLog* selection_log_ = nullptr;
    // The monotonic time of the call being served (take, collect, retry, the
    // stop), for an end its post decides.
    std::int64_t now_ns_ = 0;
    std::uint64_t selections_made_ = 0;
    std::vector<std::uint64_t> selection_ends_;  // per SelectionEnd
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> free_;  // free slots; reserved to their count
    std::vector<Retry> retries_;       // reserved to RETRY_CAPACITY
    std::atomic<std::uint64_t> dropped_{0};
    std::uint64_t last_ticket_ = 0;   // the last dispatch's (D-181)
    std::uint32_t generation_ = 0;    // the generation attached to (D-213)
    std::uint64_t config_epoch_ = 0;  // the configuration's (D-217)
    std::atomic<std::uint64_t> stale_{0};
    std::size_t unanswered_ = 0;
    bool posted_ = false;
    bool abandoning_ = false;  // the stop: no result is held any more
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMMAND_CORE_H
