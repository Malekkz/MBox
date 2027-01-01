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
//     limit. After a crash it keeps the level it had, which may be a
//     running level, while every other output ends at its safe level on a
//     controller that keeps a released line's level (13.4). Interim: skip
//     and log, pending CS 0.22 (D-275), which forbids write limits on local
//     outputs (the SCADA reviews of the 287-d plan, C, and of PR 361).
//
// Main thread of the step's own process; allocates; not real-time.

#include "running_config.h"
#include "scada/common/log.h"
#include "scada/confstore/store.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/load.h"
#include "scada/driver/transport.h"
#include "scada/tag/scada_tag.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace scada::driver::detail {

// The stop step's bound (13.4): no channel is begun or tried again after it.
inline constexpr std::int64_t STOP_STEP_BOUND_NS = 5'000'000'000;
// Between two tries of what can pass: a line another process still holds,
// or a write the backend could not make.
inline constexpr std::int64_t STOP_STEP_RETRY_NS = 100'000'000;

// How the step waits for `wait_ns` between two tries; a test moves its clock.
using StepWait = std::function<void(std::int64_t wait_ns)>;
void sleep_for(std::int64_t wait_ns) noexcept;

// What the step did, for its log and its exit status (#107).
struct StopStepReport {
    std::size_t channels = 0;  // channels that run, each tried once
    std::size_t opened = 0;    // of them opened
    // ABSENT: no device of the channel is on the unit (an unplugged chip),
    // so it has no line to write. Final, and not a failure (D-351).
    std::size_t absent = 0;
    // Not opened: still FAILED at the bound (their lines are as the stop
    // left them).
    std::size_t not_opened = 0;
    // Of `not_opened`: REFUSED, the configuration asks of this unit what its
    // backend cannot serve (13.5; #675). Tried once, never again, and a
    // failure.
    std::size_t refused = 0;
    std::size_t written = 0;  // writes answered OK
    // REFUSED, NOT_WRITTEN or UNKNOWN at the last try, or its channel was
    // not opened or not begun.
    std::size_t not_written = 0;
    std::size_t held = 0;          // outputs the backend holds (W1)
    std::size_t limited = 0;       // outputs with `write_limits`
    std::size_t not_compiled = 0;  // `on_shutdown` not compiled (fail closed)
    // Channels not begun because the bound had passed.
    std::size_t not_begun = 0;
    // Memory ran out: a channel may have been left as the stop left it.
    bool out_of_memory = false;
};

// Runs the stop step on `config`: every output of a channel that runs
// (enabled, `not_run` empty) has its `at_start` set to HOLD for the open,
// then the step above. `log`, when not null, gets one record per output
// not written, per channel not opened or not begun, and one at the end.
// No channel: an empty report, nothing done (13.4 "exits 0"). A channel
// with nothing to write, one of inputs only included, is not opened (D-411).
//
// Every channel is tried once, then the ones that can still pass again until
// the bound: a channel whose open is FAILED (a line the ended process or
// another still holds), and an output whose write is NOT_WRITTEN or UNKNOWN
// (a blocked bus). Its channel stays open meanwhile, so that no line
// already written is released early. ABSENT and REFUSED are final; an
// ABSENT channel is no failure: its outputs are not logged as writes that
// failed, and it is counted apart (`absent`, CHANNELS_ABSENT; D-351).
[[nodiscard]] StopStepReport run_stop_step(
    const Hal& hal, CompiledConfig& config, const Clock& clock, LogQueue* log,
    const StepWait& wait = sleep_for) noexcept;

// What a look at the current generation found (13.4: the step reads the
// expanded file "whose config_hash is the current generation's ... or the
// active version's when there is no generation").
struct GenerationLook {
    enum class Kind : std::uint8_t {
        FOUND,    // a generation runs: `config_hash` is its, lower-case hex
        NONE,     // no generation: no base directory or no `current`
        DAMAGED,  // `current` is there, but the generation it names, or its
                  // header, is not (ENOENT with `current` present)
        REFUSED,  // any other failure of the look: `reason` says which
    };
    Kind kind = Kind::REFUSED;
    std::string config_hash;
    std::string reason;
};

// Looks at the current generation as an observer (TD 11.4). ENOENT from
// `scada_tag_observe_opts` is NONE only when `current` itself is absent
// from the base directory (lstat; TD 3.1), and DAMAGED when it is there:
// the tag library answers ENOENT for a generation directory or header that
// is gone too (the SCADA review of PR 361). Any other failure is REFUSED,
// a generation not running (EAGAIN), retiring, refused permissions or
// layout included. `opts` as for `scada_tag_observe_opts` (tests); null:
// the defaults.
[[nodiscard]] GenerationLook look_at_generation(
    const scada_attach_opts* opts) noexcept;

// Whether a look that failed other than with NONE falls back to the active
// version too. No (D-274): the active version may be another
// configuration whose lines differ, so its safe values could drive the
// wrong line, while a step that does nothing leaves the lines as the stop
// left them, which 13.4's crash safety already puts on the hardware.
inline constexpr bool STEP_FALLS_BACK_ON_A_REFUSED_LOOK = false;

// What the stop step loads.
struct StepLoad {
    enum class Source : std::uint8_t {
        RUNNING,     // the configuration `scada-io` recorded (D-354)
        GENERATION,  // the current generation's file
        ACTIVE,      // the active version's: there is no generation
        NO_FILE,     // the active version has no file of the process: no
                     // channel, nothing to do (13.4 "exits 0")
        NOTHING,     // nothing can be loaded: `reason` says why
    };
    Source source = Source::NOTHING;
    std::unique_ptr<CompiledConfig> config;
    // Why the recorded configuration was not used, when it was not: REASON
    // of `io-safe-running-unusable`.
    std::string_view running_unusable;
    // For NOTHING, which case it was (CASE of `io-safe-not-loaded`):
    // `observe_refused`, `damaged`, `no_match`, `refused`, `unreadable`,
    // or `active_unreadable` (the lead's ruling, D-274); `running_unreadable`
    // for the recorded configuration, or a version that may be it (D-354);
    // `store_unusable`.
    std::string_view case_name;
    std::string reason;
};

// The step's record of what it loaded: first, when the recorded
// configuration was not used, one ERROR record, `io-safe-running-unusable`,
// with REASON. Then for NOTHING one ERROR record,
// `io-safe-not-loaded`, with CASE and REASON, saying that no safe state was
// applied; otherwise one NOTICE record, `io-safe-loaded`, with SOURCE. `log`
// may be null.
void log_step_load(const StepLoad& load, LogQueue* log,
                   const Clock& clock) noexcept;

// The step's exit status fails (13.4): no configuration could be loaded, or
// an output could not be written.
[[nodiscard]] bool step_failed(const StepLoad& load,
                               const StopStepReport& report) noexcept;

// The recorded configuration's load, or nothing with why it is not usable
// in `unusable`: no record to trust, or no version that is it (`no_match`).
// Compiled with `hal`. May throw std::bad_alloc.
[[nodiscard]] std::optional<StepLoad> load_running(
    const confstore::Store& store, std::string_view process,
    const RunningRead& running, const Hal& hal, const ZoneSource& zones,
    std::string_view& unusable);

// The stop step's choice of file (13.4, D-354): the configuration `running`
// names, when a version of the store carries both its `config_id` and its
// `config_hash`, and only that one: if it cannot be loaded, NOTHING. When
// the record is missing or not usable, or no version matches it, the rule
// without a record, below.
//
// Without a record: the generation's when `look`
// found one, through `load_generation`; the active version's when it found
// none, through `hold_version_file` and `load_held`; NOTHING for a refused
// look (STEP_FALLS_BACK_ON_A_REFUSED_LOOK) and for any load that is not
// LOADED, which is never replaced by another version's. Compiled with
// `hal`.
[[nodiscard]] StepLoad stop_step_load(const confstore::Store& store,
                                      std::string_view process,
                                      const RunningRead& running,
                                      const GenerationLook& look,
                                      const Hal& hal,
                                      const ZoneSource& zones) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_STOP_STEP_H
