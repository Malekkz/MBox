#ifndef SCADA_DRIVER_SRC_CHANNEL_END_H
#define SCADA_DRIVER_SRC_CHANNEL_END_H

// Which local outputs end when their channels end while the process goes on
// (a reload or a generation change; driver interface contract 8.13.1, 13.5;
// #107, #528, D-355). Review by a person: fail-safe output behaviour. Main
// thread; may allocate.

#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/reload.h"
#include "scada/driver/sample_processing.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace scada::driver::detail {

// At a generation change the wait for the new version's file, from the
// RETIRING seen: past it every output takes its `on_shutdown` (Q5 on #528).
// At least five times the 99th percentile of the loader's read and compile
// of a large site's `io` file (GenerationReadPerf), and half of the 1 s that
// the drain has (TD 11.3), so that the `on_shutdown` writes fit after it.
inline constexpr std::int64_t GENERATION_READ_BOUND_NS = 500'000'000;

// The lines a channel of the new configuration takes over from the channel
// of the same name in the old one (13.5's hand-over; D-404): `changes` has
// one entry per point of the new channel, as the backend's
// `classify_change` gave them, run when the new configuration was loaded.
struct LineHandOver {
    std::uint32_t old_channel = 0;
    std::uint32_t new_channel = 0;
    std::vector<LineChange> changes;
};

// One output's target carried across a hand-over (D-404): its tag's state
// as shown, and the value last written OK to its line.
struct OutputSeed {
    // What the take-over shows: the state as it was; or the safe value as
    // an OK write of it, which the limit (G6) wrote while the lines were
    // held; or BAD with NOT_INIT, where that write's result is not known.
    enum class Shown : std::uint8_t { AS_IT_WAS = 0, SAFE, NOT_KNOWN };
    PointState state{};
    std::optional<RawValue> written;
    Shown shown = Shown::AS_IT_WAS;
};

struct ChannelEnd {
    // Every output writes its `on_shutdown` (a reload through the detach),
    // else only those in `gone`. A flag of its own, so that an empty list
    // ends no output rather than all.
    bool every = false;
    // The outputs the new configuration no longer serves. One of them with
    // `on_shutdown: hold` is left at its level with no writer, which is
    // journalled and logged (the committee on #528, Q3).
    std::vector<OutputAt> gone;
    // Local channels (D-404): the lines each channel served in both hands
    // over; empty for a remote protocol and when every output ends.
    std::vector<LineHandOver> handovers;
};

// Every output `config` serves: none of a disabled device or channel
// (D-334), whose lines are not in the open, or of a channel not run.
[[nodiscard]] std::vector<OutputAt> served_outputs(
    const CompiledConfig& config);

// The outputs `old` serves and `now` does not: removed, or disabled with
// their device or channel, or perhaps on another line under the same name,
// whose old line then has no writer (F1 of the SCADA ruling; D-355).
[[nodiscard]] std::vector<OutputAt> gone_outputs(const CompiledConfig& old,
                                                 const CompiledConfig& now);

// For local channels (13.5's hand-over; D-404), by the backend's
// classification of each line instead of `gone_outputs`' names: the
// outputs `old` serves whose line `now` does not keep. Those removed or
// disabled, those whose line is REPLACE, and those no point of `now`
// corresponds to (a line `now` reads, or none). `handovers` gets one entry
// per channel served in both under the same name. May throw
// std::bad_alloc.
[[nodiscard]] std::vector<OutputAt> gone_lines(
    const CompiledConfig& old, const CompiledConfig& now, const Hal& hal,
    std::vector<LineHandOver>& handovers);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_CHANNEL_END_H
