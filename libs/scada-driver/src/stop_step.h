#ifndef SCADA_DRIVER_SRC_STOP_STEP_H
#define SCADA_DRIVER_SRC_STOP_STEP_H

// The stop step of local outputs (driver interface contract 13.4; #287
// slice 287-d2, D-274): what `scada-io-safe` (#107) does after every stop
// of `scada-io`, a crash, an orderly stop (where it repeats what the stop
// did) and a failed start. For each channel that runs: open it with every
// output requested as `hold`, so that no line changes on the way; write
// each output's `on_shutdown` value (`safe` or `release`) with
// `set_safe_state`, from the one fail-safe table; release the lines.
//
// Not written, each logged as not carried out:
//   - an output whose backend cannot write it (CompiledOutput::held, W1):
//     nothing is sent to it;
//   - an output whose target has `write_limits` (DI 8.9): the budget the
//     process kept died with it, so a write here could pass the day's
//     limit. Its safe state after a crash rests on the hardware, as every
//     local output's does once its line is released (13.4 "Crash safety";
//     the SCADA review of the 287-d plan, C).
//
// Main thread of the step's own process; allocates; not real-time.

#include "scada/common/log.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/transport.h"

#include <cstddef>
#include <cstdint>

namespace scada::driver::detail {

// The stop step's bound (13.4): no channel is begun after it.
inline constexpr std::int64_t STOP_STEP_BOUND_NS = 5'000'000'000;

// What the step did, for its log and its exit status (#107).
struct StopStepReport {
    std::size_t channels = 0;  // channels that run, each tried once
    std::size_t opened = 0;    // of them opened
    // Not opened: FAILED or ABSENT (their lines are as the stop left them).
    std::size_t not_opened = 0;
    std::size_t written = 0;       // writes answered OK
    std::size_t not_written = 0;   // REFUSED, NOT_WRITTEN or UNKNOWN
    std::size_t held = 0;          // outputs the backend holds (W1)
    std::size_t limited = 0;       // outputs with `write_limits`
    std::size_t not_compiled = 0;  // `on_shutdown` not compiled (fail closed)
    // Channels not begun because the bound had passed.
    std::size_t not_begun = 0;
};

// Runs the stop step on `config`: every output of a channel that runs
// (enabled, `not_run` empty) has its `at_start` set to HOLD for the open,
// then the step above. `log`, when not null, gets one record per output
// not written, per channel not opened or not begun, and one at the end.
// No channel: an empty report, nothing done (13.4 "exits 0").
[[nodiscard]] StopStepReport run_stop_step(const Hal& hal,
                                           CompiledConfig& config,
                                           const Clock& clock,
                                           LogQueue* log) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_STOP_STEP_H
