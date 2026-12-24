#ifndef SCADA_TEST_DEMOTION_BOUNDS_H
#define SCADA_TEST_DEMOTION_BOUNDS_H

// Test support: the time bounds of a device's demotion and recovery, from
// its keys, for the 300-device test's slice 108-b (issue #108; decision
// D-339) and the unit tests of the same formulas on the channel engine's
// simulated clock. Each bound is the driver interface contract's rule
// written term by term; a test computes its bounds here from the keys it
// configured and prints them with its result, never as literals (the
// committee's rulings on #108, "Demotion and recovery bounds").
//
// Two failure modes, each with its own derivation:
//
// - SILENT: the unit does not answer. Each request fails after its
//   attempts, `1 + retries` time-outs (DI 7.1).
// - TARGET_SILENT: a gateway answers that the unit did not answer (a
//   Modbus exception 0x0B), `answer` after the request. One failed request,
//   counted and never retried (DI annex A; the retry rule covers time-outs
//   only).
//
// The terms (DI 6.2 step 3, with R = 4, 7.1, 7.4; D-140's J2):
//
// - the time to the request's next due time, at most one period P of its
//   poll group;
// - the requests of the channel's other units due ahead of it in 3a, each
//   at most one exchange T, times (1 + 1/R);
// - the attempts of one failure: (1 + retries) x (T + q) for SILENT, one
//   exchange `answer` for TARGET_SILENT; the first failure is in 3a, so
//   its attempts take (1 + 1/R) as long at most;
// - each later failure: a failing request comes back to 3b only when its
//   group's cycle reaches it again (`Scheduler::pass_over_failing`), so it
//   first waits for its next due time, at most P, unless the device has
//   `demote_after` or more requests in one period; then (1 + R) times its
//   attempts, the 3b share;
// - the probes: each `backoff` after the last failed probe ended, doubling
//   to `backoff_max`, a probe's time-out at most 1 s; a probe goes only in
//   time no due request needs. When a poll falls due within its time-out,
//   the probe waits only for the window before that poll; such a windowed
//   probe that times out is no failed probe, and its due time stands
//   (D-140, J1), so one due probe may be two sends. A probe that found no
//   window goes as a floor probe once it has waited PROBE_FLOOR time-outs
//   past its due time, at the latest (overdue devices + 1) x (PROBE_FLOOR
//   + 1) probe time-outs after that (D-140, N1);
// - the observation step of the test that reads the state.

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace scada::test {

using Duration = std::chrono::nanoseconds;

// The contract constant R of DI 6.2 step 3b: the failing requests get at
// most and at least 1/(1 + R) of a busy line.
inline constexpr std::int64_t FAILING_SHARE_R = 4;

// DI 7.4: a probe's time-out is the device's, at most 1 s.
inline constexpr Duration PROBE_TIMEOUT_CAP = std::chrono::seconds(1);

// D-140 (J1, N1): the probe time-outs a probe waits past its due time for a
// window before it goes as a floor probe; the scheduler's `PROBE_FLOOR`.
inline constexpr std::int64_t PROBE_FLOOR = 10;

enum class FailureMode : std::uint8_t {
    SILENT,         // no answer: each attempt times out
    TARGET_SILENT,  // a gateway's 0x0B answer, `answer` late, never retried
};

// The keys and the channel of one dying device.
struct FailureKeys {
    FailureMode mode = FailureMode::SILENT;
    Duration timeout{};  // T: the device's `timeout`
    Duration quiet{};    // q: the line's quiet time, 0 on TCP (DI 7.2)
    Duration answer{};   // the 0x0B answer's delay (TARGET_SILENT only)
    Duration period{};   // P: the period of the device's poll group
    Duration pacing{};   // the device's `min_request_interval`
    Duration backoff{};
    Duration backoff_max{};
    std::int64_t retries = 0;
    std::int64_t demote_after = 0;
    // The device's requests in one period of its group (`requests_per_scan`
    // for one group): with `demote_after` of them or more, the failures of
    // one cycle demote it without waiting for the next.
    std::int64_t requests_per_period = 1;
    // The units of the channel, the device's own included.
    std::int64_t units = 1;
    // The channel's dead devices that wait for probes, this one included.
    std::int64_t dead_on_channel = 1;
    // The identity read before RUNNING (DI 7.4: INITIALISING), if any.
    bool identity = false;
};

// One exchange that fails: a time-out (and the quiet time after it), or
// the 0x0B answer.
[[nodiscard]] inline Duration failing_exchange(const FailureKeys& keys) {
    return keys.mode == FailureMode::SILENT ? keys.timeout + keys.quiet
                                            : keys.answer;
}

// The attempts of one counted failure: 1 + retries for a time-out, one for
// the 0x0B answer, which is never retried.
[[nodiscard]] inline std::int64_t attempts(const FailureKeys& keys) {
    return keys.mode == FailureMode::SILENT ? 1 + keys.retries : 1;
}

// One counted failure, its attempts back to back.
[[nodiscard]] inline Duration one_failure(const FailureKeys& keys) {
    return attempts(keys) * failing_exchange(keys);
}

// The cycles after the first that the failures need: none when one period
// holds `demote_after` requests.
[[nodiscard]] inline std::int64_t later_cycles(const FailureKeys& keys) {
    const std::int64_t per_cycle =
        std::max<std::int64_t>(1, keys.requests_per_period);
    return (keys.demote_after + per_cycle - 1) / per_cycle - 1;
}

// The longest wait for the first attempt from the moment the unit died: its
// next due time, then the other units' due requests ahead of it in 3a, each
// at most one exchange T.
[[nodiscard]] inline Duration first_attempt_latest(const FailureKeys& keys) {
    const Duration ahead = (keys.units - 1) * keys.timeout;
    return keys.period + ahead + ahead / FAILING_SHARE_R;
}

// Demotion, measured from the moment the unit died.
// Earliest: the later cycles' periods and the last failure's attempts, or
// all the failures back to back, whichever is longer.
[[nodiscard]] inline Duration demotion_earliest(const FailureKeys& keys) {
    return std::max(later_cycles(keys) * keys.period + one_failure(keys),
                    keys.demote_after * one_failure(keys));
}

// Latest: the first attempt's wait, the first failure in 3a, then each
// later failure's wait for its due time and its 3b share; and the
// observation step.
[[nodiscard]] inline Duration demotion_latest(const FailureKeys& keys,
                                              Duration observation) {
    const Duration first =
        one_failure(keys) + one_failure(keys) / FAILING_SHARE_R;
    const Duration later =
        (keys.demote_after - 1) * (1 + FAILING_SHARE_R) * one_failure(keys);
    return first_attempt_latest(keys) + first +
           later_cycles(keys) * keys.period + later + observation;
}

// BAD with COMM_FAIL on the device's points (D-140, J2), from the moment
// the unit died. SILENT: once its failure is counted after its retries, or
// at the latest max(P, retries x T) after its first time-out. TARGET_SILENT:
// at the first answer, which is a counted failure.
[[nodiscard]] inline Duration verdict_earliest(const FailureKeys& keys) {
    return one_failure(keys);
}

[[nodiscard]] inline Duration verdict_latest(const FailureKeys& keys,
                                             Duration observation) {
    const Duration after_first =
        keys.mode == FailureMode::SILENT
            ? keys.timeout + std::max(keys.period, keys.retries * keys.timeout)
            : keys.answer;
    return first_attempt_latest(keys) + after_first + observation;
}

// A point's `max_age` that makes it STALE after its last good read and
// before the verdict (the committee's ruling Q2): above one period, so a
// live device never shows it, and below the period plus the failure's
// attempts, the earliest the verdict can come after the last good read.
// SILENT only: a TARGET_SILENT verdict comes within the period's margin.
[[nodiscard]] inline Duration stale_max_age(const FailureKeys& keys) {
    return keys.period + one_failure(keys) / 3;
}

// The latest a point is STALE after its last good read: its `max_age`,
// then the exchange in flight, at most one time-out, since STALE is checked
// at every transaction boundary (DI 7.5), and the observation step.
[[nodiscard]] inline Duration stale_latest(const FailureKeys& keys,
                                           Duration max_age,
                                           Duration observation) {
    return max_age + keys.timeout + observation;
}

// The back-off before probe `index` (0 for the first after demotion):
// `backoff`, doubling at each failed probe, at most `backoff_max`.
[[nodiscard]] inline Duration probe_backoff(const FailureKeys& keys,
                                            std::int64_t index) {
    Duration backoff = keys.backoff;
    for (std::int64_t step = 0; step < index && backoff < keys.backoff_max;
         ++step) {
        backoff *= 2;
    }
    return std::min(backoff, keys.backoff_max);
}

// A probe's time-out: the device's, at most 1 s (DI 7.4).
[[nodiscard]] inline Duration probe_timeout(const FailureKeys& keys) {
    return std::min(keys.timeout, PROBE_TIMEOUT_CAP);
}

// How long a failed probe lasts: its time-out, or the 0x0B answer.
[[nodiscard]] inline Duration failed_probe(const FailureKeys& keys) {
    return keys.mode == FailureMode::SILENT ? probe_timeout(keys) : keys.answer;
}

// The longest from a probe's due time to the send of the probe that
// counts: no window, so PROBE_FLOOR probe time-outs to its floor, then the
// floor probes' spacing, (overdue devices + 1) x (PROBE_FLOOR + 1) probe
// time-outs, and the device's pacing (D-140, J1 and N1). A windowed probe
// before it lies within that wait.
[[nodiscard]] inline Duration probe_wait_latest(const FailureKeys& keys) {
    return (PROBE_FLOOR + (keys.dead_on_channel + 1) * (PROBE_FLOOR + 1)) *
               probe_timeout(keys) +
           keys.pacing;
}

// From a due probe of a revived device to GOOD on its points: the probe's
// wait and its exchange, INITIALISING (the identity read when configured,
// one exchange and the pacing; else none; `startup_grace` delays nothing),
// then the group's first poll within one period and its exchange, and the
// observation step.
[[nodiscard]] inline Duration recovery_latest(const FailureKeys& keys,
                                              Duration observation) {
    const Duration identity =
        keys.identity ? keys.timeout + keys.pacing : Duration::zero();
    return probe_wait_latest(keys) + probe_timeout(keys) + identity +
           keys.period + keys.timeout + observation;
}

}  // namespace scada::test

#endif  // SCADA_TEST_DEMOTION_BOUNDS_H
