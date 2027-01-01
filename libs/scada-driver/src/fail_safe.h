#ifndef SCADA_DRIVER_SRC_FAIL_SAFE_H
#define SCADA_DRIVER_SRC_FAIL_SAFE_H

// The fail-safe state machine of local outputs (driver interface contract
// 8.13.2 to 8.13.4; #287 slice 287-c; D-253). Review by a person:
// fail-safe output behaviour.
//
// The table is built outside the cycle (it allocates) and stepped on the
// scan thread (it does not): no lock, no system call, no I/O. Time comes
// in as `now` (CLOCK_MONOTONIC nanoseconds), so a test drives it with any
// clock. What the table reads of the world comes in per output and per
// cycle as a FailSafeInput; what it decides goes out as the writes `due`
// gives, the state of each output (`<output>.failsafe`, 8.13.3) and the
// records of its journal ring, which another thread drains (8.13.5).
//
// Every call but `take_record` and `unjournalled` comes from the scan
// thread alone, `attach`, `shutdown` and `generation_limit` included: each
// may journal, and the ring has a single producer (D-253).

#include "scada/common/realtime.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/tag/scada_tag.h"
#include "spsc_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver::detail {

// The fail-safe state of an output, by the values of `<output>.failsafe`
// (8.13.3).
enum class FailSafeState : std::uint8_t {
    NONE = 0,     // no condition holds, or its action is `hold`
    APPLIED = 1,  // a condition holds and its write was answered OK
    PENDING = 2,  // a condition holds and the writer is still trying
    FAILED = 3,   // a condition holds and the writer stopped trying
};

// The condition that holds for an output. When more than one holds, the
// highest value is the one acted on (D-253): an orderly stop's
// `on_shutdown` first, then the generation change, then control lost.
enum class FailSafeCondition : std::uint8_t {
    NONE = 0,
    CONTROL_LOST = 1,
    GENERATION = 2,
    SHUTDOWN = 3,
};

// How the process that owns an output's auto request tag reads (8.13.2
// rule 2): UP, DOWN, or NOT_KNOWN when it reads down but a region of
// another process was refused at the latest look (TD 3.3 and 2.2; #308).
enum class ControlRead : std::uint8_t { UP = 0, DOWN, NOT_KNOWN };

// Whether NOT_KNOWN counts as DOWN for rule 2. It does (the SCADA review
// of the 287-c plan; D-253): a refused region reads as missing (TD 3.3),
// a missing region is down (TD 10.1), and a missed loss of control is
// worse than a spurious safe action (reference 6.5). The owner ruled so
// on #308 (2026-12-08).
inline constexpr bool NOT_KNOWN_IS_DOWN = true;

// The longest repeat interval after timeouts (8.13.4).
inline constexpr std::int64_t FAILSAFE_MAX_INTERVAL_NS = 60'000'000'000;

// How old the refusal hand-over may be and still mark a down process
// NOT_KNOWN (D-253): two looks of the tag library at a missing region,
// which it makes at most once a second (TD 3.3).
inline constexpr std::int64_t REFUSAL_MAX_AGE_NS = 2'000'000'000;

// The refusal flag of `scada_tag_map_status` (`refused_now` above 0),
// handed from the thread that may call it (it is not real-time) to the
// scan thread: one word, the time of the look and the flag, written with
// release and read with acquire, so that no lock is shared.
class RefusalHandover {
public:
    // The thread that calls `scada_tag_map_status`: the look made at
    // `mono_ns` (above 0) found `refused` regions refused now.
    void publish(std::int64_t mono_ns, bool refused) noexcept;

    // Scan thread: true only if a look within `max_age_ns` of `now` found
    // a refusal. A hand-over never made, or older, is false, so that a
    // down process reads DOWN (the SCADA review: a stale hand-over counts
    // as down).
    SCADA_RT [[nodiscard]] bool refused_fresh(
        std::int64_t now, std::int64_t max_age_ns) const noexcept;

private:
    std::atomic<std::uint64_t> word_{0};  // time << 1 | refused; 0: none
};

// Rule 2 for one process, from what `scada_proc_status` (real-time safe)
// returned now and the hand-over's verdict: UP only for a call that
// returned SCADA_OK with `down` 0, so a stale "up" cannot arise; otherwise
// NOT_KNOWN when `refused_fresh`, else DOWN.
SCADA_RT [[nodiscard]] ControlRead judge_control(
    int code, const scada_proc_status_t& status, bool refused_fresh) noexcept;

// The refusal feed (D-272): the thread that may call
// `scada_tag_map_status` (the main thread; not real-time) hands each look
// to the scan thread. A call that failed (`code` not SCADA_OK) publishes no
// refusal, so that a down process reads DOWN, as rule 2 requires when the
// cause is not known (#308). `mono_ns` is the look's CLOCK_MONOTONIC time.
void feed_refusal(RefusalHandover& handover, int code,
                  const scada_map_status& status,
                  std::int64_t mono_ns) noexcept;

// Rule 2 for one process on the scan thread (D-272): what
// `scada_proc_status` returned now (`code`, `status`), judged with the
// hand-over's verdict at `now` and REFUSAL_MAX_AGE_NS. The tag-backed host
// of #107 calls it once per cycle per process.
SCADA_RT [[nodiscard]] ControlRead read_control(
    int code, const scada_proc_status_t& status,
    const RefusalHandover& handover, std::int64_t now) noexcept;

// What the table reads for one output in one cycle.
struct FailSafeInput {
    // The output's mode tag (`<output>.mode`), judged by rule 1 as check 5
    // judges AUTO (`mode_reads_auto`).
    TagReading mode{};
    // The owner of its auto request tag (`judge_control`).
    ControlRead control = ControlRead::DOWN;
    // Check 8 for the output's device: usable now (for a local output:
    // its channel is open). No write goes to a device that is not; one
    // goes at once when it returns.
    bool device_usable = false;
    // The heartbeat timeout of the same owner (`heartbeat_timeout_ms` of
    // `scada_proc_status`, TD 10.1), in ns; 0: not known, and the default
    // of a process (`DEFAULT_SUPERSEDE_HEARTBEAT_NS`) is taken. A request
    // holds control lost off for the longer of `after` and this (D-276).
    std::int64_t heartbeat_timeout_ns = 0;
};

// The heartbeat timeout taken when the owner's is not known: TD's default
// for a process (3 s; CS 12.2), the longest default. An owner configured
// above it (up to 600 s) gets a shorter hold than its own timeout; that errs
// toward the safe action, since rules 1 and 2 already judge control lost
// (D-276).
inline constexpr std::int64_t DEFAULT_SUPERSEDE_HEARTBEAT_NS = 3'000'000'000;

// A write the table wants sent now: the output's row and the order its
// action sends (`OutputFailSafe::safe` or `release`).
struct FailSafeWrite {
    std::uint32_t row = 0;
    OrderChoice choice{};
};

// What a journal record says (8.13.3 "Journal").
enum class FailSafeEvent : std::uint8_t {
    STATE = 1,    // the state changed from `from` to `to`
    FIRST_WRITE,  // the first write of the condition was handed out
    NOT_APPLIED,  // the stop ended with the row PENDING: left to the stop
                  // step (13.4; D-254)
    // A write's answer came after its row had changed (a helper's late
    // result, D-359): the line holds what was written, or may, but no
    // current condition asked for it. `from` and `to` are the row's state.
    LATE_WRITE,
    LEVEL_UNKNOWN,  // the row's channel went away (GONE, 13.5): the level
                    // its write set is no longer known, so APPLIED went back
                    // to PENDING (the committee's rule 1 on #525; D-351)
    REOPEN,         // the output's level was set by its channel's reopen, which
                    // requested it at its safe value, whatever the row's state
    // (#640, D-399). PENDING went to APPLIED where that value is
    // the row's write (the committee on #525, D-351); else `from`
    // and `to` are the row's state, unchanged
    // A hand-over requested the output's new line at its safe value: a
    // REPLACE or a new line, by its `at_start` (D-404; the SCADA review of
    // PR 663). `from` and `to` are the row's state, unchanged.
    REPLACED,
};

// One journal record. `control` is the read of rule 2 when the condition
// started (NOT_KNOWN: the process read down with a refusal at the latest
// look, #308), for a CONTROL_LOST record.
struct FailSafeRecord {
    std::int64_t mono_ns = 0;
    std::uint32_t row = 0;
    FailSafeEvent event = FailSafeEvent::STATE;
    FailSafeState from = FailSafeState::NONE;
    FailSafeState to = FailSafeState::NONE;
    FailSafeCondition condition = FailSafeCondition::NONE;
    ControlRead control = ControlRead::UP;
};

// The raw value a fail-safe order writes (8.4): an `on` or `off` list's
// fixed pattern, or the configured value's pattern in the raw type the
// output writes. The scan engine's writes and the stop step's take it from
// here, so both send the values of the one fail-safe table (13.5).
SCADA_RT [[nodiscard]] RawValue fail_safe_raw(
    const CompiledPoint& point, const CompiledOutput& output,
    const OrderChoice& choice) noexcept;

class FailSafeTable {
public:
    // One row per entry of `outputs`, in order (each pointer must outlive
    // the table), and a journal ring of `journal_capacity` records.
    // `grace_ns` is `control_attach_grace` (8.13.2 rule 3). The writer
    // counts as attached at `attach_ns`. Allocates; may throw
    // std::bad_alloc.
    FailSafeTable(std::span<const CompiledOutput* const> outputs,
                  std::int64_t grace_ns, std::int64_t attach_ns,
                  std::size_t journal_capacity);

    [[nodiscard]] std::size_t rows() const noexcept { return rows_.size(); }

    // The writer attached again (a restart or reattach, 8.13.3): every
    // row goes to NONE with no write, and the grace starts again at `now`.
    SCADA_RT void attach(std::int64_t now) noexcept;

    // The writer's stop signal (8.13.2 "Shutdown"): every row takes
    // `on_shutdown`, over any other condition, until the process ends.
    SCADA_RT void shutdown(std::int64_t now) noexcept;

    // The channel of `row` ends while the process goes on (a reload or a
    // generation change; the committee on 107-c2b, Q4; D-353): the row takes
    // `on_shutdown` as at the stop, but its write is sent once, whatever the
    // device's last call said, since the line is released right after it
    // and there is no later chance. An answer other than OK ends it FAILED,
    // with a NOT_APPLIED record. Kept until `attach`.
    SCADA_RT void end(std::uint32_t row, std::int64_t now) noexcept;
    [[nodiscard]] bool ending(std::uint32_t row) const noexcept {
        return rows_[row].ending;
    }
    // No row ends on its own any more: an end given up for the stop, which
    // ends every row (#702, D-419). Each row keeps its condition and state.
    SCADA_RT void clear_ending() noexcept {
        for (Row& row : rows_) {
            row.ending = false;
        }
    }

    // The writer's own measure of the generation limit passed after the
    // RETIRING it saw (8.13.2 "Generation change"; CS 13.5, G6): every row
    // goes safe, `hold` outputs included, until the writer reattaches.
    SCADA_RT void generation_limit(std::int64_t now) noexcept;

    // Rules 1 to 4 and the ends of control lost for `row`, then the
    // condition that holds by precedence and its action. Call once per
    // cycle per row, before `due`.
    SCADA_RT void evaluate(std::uint32_t row, std::int64_t now,
                           const FailSafeInput& input) noexcept;

    // True, with `out` filled, if a write of `row` is to be sent now: the
    // row is PENDING, its device read usable at the last `evaluate` (a row
    // that ends is sent once without it), its
    // output is written by its protocol (no `held` reason), and its repeat
    // time has come. The caller sends it,
    // then reports `result`. Journals the first write of the condition.
    SCADA_RT [[nodiscard]] bool due(std::uint32_t row, std::int64_t now,
                                    FailSafeWrite& out) noexcept;

    // Whether `due` would give a write of `row` at `now`, with nothing
    // changed: the scan thread asks for a write budget first (D-272).
    SCADA_RT [[nodiscard]] bool would_send(std::uint32_t row,
                                           std::int64_t now) const noexcept;

    // The answer to the write `due` gave (13.5 "Results"): OK moves to
    // APPLIED; REFUSED and UNKNOWN each count a refusal, FAILED at
    // `max_refusals`, else a repeat after the interval, which UNKNOWN (a
    // timeout) doubles up to FAILSAFE_MAX_INTERVAL_NS; NOT_WRITTEN stays
    // PENDING, counts no refusal and is sent again after `failsafe_retry`,
    // not doubled, or at once when the device returns. Ignored unless
    // PENDING.
    SCADA_RT void result(std::uint32_t row, std::int64_t now,
                         HalWriteResult result) noexcept;

    // Which attempt of `row` a write `due` gives belongs to: bumped at every
    // change of the row's state or condition (D-359). A write's answer
    // reported with `result` must carry the attempt it was sent under; an
    // answer of an older attempt is `late`.
    [[nodiscard]] std::uint32_t attempt(std::uint32_t row) const noexcept {
        return rows_[row].attempt;
    }

    // The answer to a write of an older attempt of `row` (D-359): the row is
    // not changed, since the write belongs to no current condition. An
    // answer that may have reached the line (OK, REFUSED, UNKNOWN) is
    // journalled LATE_WRITE, so that the audit shows a write landed that no
    // current row asked for; NOT_WRITTEN reached nothing and is not.
    SCADA_RT void late(std::uint32_t row, std::int64_t now,
                       HalWriteResult result) noexcept;

    // The device of `row` returned (a probe or a read recovered it, or its
    // channel opened again): a PENDING row is sent at once (8.13.4).
    SCADA_RT void device_returned(std::uint32_t row) noexcept;

    // The channel of `row` went away (13.5, GONE; the committee's rule 1
    // on #525, D-351): the level its write set is no longer known, so an
    // APPLIED row goes back to PENDING, journalled LEVEL_UNKNOWN, and is
    // sent at once when its channel is open again (`evaluate` sees the
    // device usable). Every other row is left as it is: PENDING still
    // waits, FAILED has stopped trying, NONE claims nothing, and a row that
    // ends had its one write answered and its line is released next.
    SCADA_RT void level_unknown(std::uint32_t row, std::int64_t now) noexcept;

    // The channel of `row` was opened again after it went away (a REOPEN
    // that succeeded, 13.5; the committee on #525, D-351). A FAILED row
    // starts again as PENDING, its refusals reset and journalled, since the
    // device may be a new one. Then, when `opened_at_safe` (the open
    // requested the output at its safe value, opens_at_safe), one REOPEN
    // record says that the open set the level, whatever the row's state
    // (#640, D-399). If the row is PENDING and its action is that safe
    // value, the open was its write: it goes to APPLIED, and nothing is
    // sent again. Every other row keeps its state: NONE claims nothing, a
    // `release` is sent at the return, and a row that ends has its one
    // write still.
    SCADA_RT void reopened(std::uint32_t row, std::int64_t now,
                           bool opened_at_safe) noexcept;
    // A reload in place (d2d-2; D-404, SCADA's rulings), before the new
    // engine's first cycle. `carry_attach`: the attach time is `from`'s, so
    // that the grace does not start again. `carry`: row `row` takes over
    // `from`'s row `old_row` whole: its state, condition and control read,
    // the grace seen over, the attempts and refusals, and the condition's
    // start, from which a changed `after` now counts. Then, where the row
    // was APPLIED and the action of its condition changed: to `hold`,
    // nothing is written and it stays APPLIED, journalled; to another
    // value, it goes back to PENDING, the new value written once.
    void carry_attach(const FailSafeTable& from) noexcept {
        attach_ns_ = from.attach_ns_;
    }
    void carry(std::uint32_t row, const FailSafeTable& from,
               std::uint32_t old_row, std::int64_t now) noexcept;
    // Scan thread, at a HANDED take-over: the hand-over requested `row`'s
    // output, a new line, at its safe value (D-404): one REPLACED record;
    // the row's state does not change (a new generation's row claims
    // nothing yet).
    SCADA_RT void replaced(std::uint32_t row, std::int64_t now) noexcept;

    // The write limit of `row`'s target is spent (8.9): PENDING becomes
    // FAILED (8.13.4 "Refusals and budgets").
    SCADA_RT void limit_spent(std::uint32_t row, std::int64_t now) noexcept;

    // The stop ended (D-254): journals NOT_APPLIED for `row` if it is
    // PENDING, and says whether it was. The thread that owned the table
    // must have ended (joined), so that the journal keeps one producer.
    bool not_applied(std::uint32_t row, std::int64_t now) noexcept;

    // A request for `row`'s output passed checks 2 to 10 (8.13.2): control
    // lost ends at once, with no write, and does not start again until
    // rule 1 or rule 2 has stopped holding. Call it before `evaluate` in
    // the same cycle, so the request supersedes the fail-safe write.
    // `source` is the request's (SCADA_SOURCE_*): an AUTO one also ends the
    // grace of rule 3 for this output until the next `attach`, whatever its
    // write is answered, since it proves that its controller acted (D-380).
    SCADA_RT void order_accepted(std::uint32_t row, std::int64_t now,
                                 std::uint8_t source) noexcept;

    // The write of the order `order_accepted` named was answered: anything
    // but OK takes the superseding back, so that control lost can start
    // again (the SCADA review of the 287-c2 plan; D-253, D-272).
    SCADA_RT void order_answered(std::uint32_t row, bool answered_ok) noexcept;

    // True while `row`'s condition is the stop or the generation limit
    // with an action that writes: an order of its output is then refused
    // with nothing sent, so that it cannot undo the safe state (the SCADA
    // review of the 287-c2 plan; D-272).
    [[nodiscard]] bool refuses_orders(std::uint32_t row) const noexcept;

    // The output of `row`, as given to the constructor.
    [[nodiscard]] const CompiledOutput& output(
        std::uint32_t row) const noexcept {
        return *rows_[row].output;
    }

    [[nodiscard]] FailSafeState state(std::uint32_t row) const noexcept;
    [[nodiscard]] FailSafeCondition condition(std::uint32_t row) const noexcept;

    // The thread that drains the journal: takes the oldest record.
    SCADA_RT [[nodiscard]] bool take_record(FailSafeRecord& out) noexcept;

    // Records the ring had no room for (`safe_unjournalled`, 8.13.5). A
    // full ring never holds back or drops a write.
    [[nodiscard]] std::uint64_t unjournalled() const noexcept {
        return unjournalled_.load(std::memory_order_relaxed);
    }

private:
    struct Row {
        const CompiledOutput* output = nullptr;
        FailSafeState state = FailSafeState::NONE;
        FailSafeCondition condition = FailSafeCondition::NONE;
        ControlRead control = ControlRead::UP;  // at the condition's start
        // Rule 3, since attach: control read UP, or an AUTO request accepted.
        bool grace_over = false;
        bool superseded = false;  // a request was accepted while 1, 2 hold
        std::int64_t superseded_ns = 0;  // when that request was accepted
        bool lost_armed = false;         // rules 1 and 2 hold after the grace
        bool device_usable = false;      // at the last evaluate
        bool first_written = false;
        bool ending = false;  // `end`: one attempt, then the line goes
        std::uint8_t refusals = 0;
        std::int64_t lost_since_ns = 0;  // when lost_armed became true
        std::int64_t next_send_ns = 0;
        std::int64_t interval_ns = 0;
        // Bumped at every change of `state` or `condition` (D-359).
        std::uint32_t attempt = 0;
    };

    SCADA_RT bool control_lost(Row& row, std::int64_t now,
                               const FailSafeInput& input) const noexcept;
    SCADA_RT void enter(std::uint32_t index, Row& row,
                        FailSafeCondition condition, std::int64_t now) noexcept;
    SCADA_RT void set_state(std::uint32_t index, Row& row, FailSafeState next,
                            std::int64_t now) noexcept;
    SCADA_RT void journal_not_applied(std::uint32_t index, const Row& row,
                                      std::int64_t now) noexcept;
    SCADA_RT void journal(const FailSafeRecord& record) noexcept;

    std::vector<Row> rows_;
    std::int64_t grace_ns_ = 0;
    std::int64_t attach_ns_ = 0;
    bool shutdown_ = false;
    bool generation_ = false;
    SpscRing<FailSafeRecord> journal_;
    std::atomic<std::uint64_t> unjournalled_{0};
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_FAIL_SAFE_H
