#ifndef SCADA_DRIVER_PACING_WARNINGS_H
#define SCADA_DRIVER_PACING_WARNINGS_H

// The framework's warnings on a poll group its channel cannot serve in its
// period (configuration schemas 10.6: CW-606 at the pacing, CW-608 on the
// line; driver interface contract 6.4, 7.1; D-122, D-341). Given by the
// compile after the devices are planned, so by every frame protocol's
// check mode at stage 7 (CS 13.1). Each figure is a lower bound, as the
// message's "about" says: only the group's own requests of one period are
// counted, never a retry, a write, another group's requests or a reply's
// processing.

#include "scada/conf/diagnostic.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace scada::driver::detail {

// CS 10.6: pacing cannot serve a poll group; its line time does not fit.
inline constexpr std::uint16_t WARNING_PACING = 606;
inline constexpr std::uint16_t WARNING_LINE_TIME = 608;

// What one poll group of a channel needs per period, at least.
struct GroupNeed {
    // At the configured pacing, as the scheduler applies it (6.4): the
    // larger of the group's requests times the channel's
    // `min_request_interval`, and of each unit's requests times the unit's
    // interval, the largest of its devices'.
    std::int64_t paced_ns = 0;
    // On a serial line (`rtu`), 0 elsewhere (CS 4.11): each request's frame,
    // its longest answer's and the 3.5-character silences after each, at
    // the channel's bit rate and character format, each request at least
    // the channel's `min_request_interval`.
    std::int64_t line_ns = 0;
};

// The needs of each poll group of `channel`, in the order of its
// `poll_groups`, from its enabled devices' plans; every need 0 on a
// disabled channel. Encodes each request of a serial channel with
// `protocol` to learn its sizes; a request it refuses to encode counts
// nothing on the line. Saturates; allocates.
[[nodiscard]] std::vector<GroupNeed> group_needs(const CompiledChannel& channel,
                                                 const FrameProtocol& protocol);

// A duration of a warning's message, rounded up to the millisecond and
// written as the configuration writes durations: `2s`, `1500ms`.
[[nodiscard]] std::string warning_duration(std::int64_t duration_ns);

// Adds to `out` CW-606 for each poll group of `channel` whose `paced_ns`
// exceeds its period, and CW-608 for each whose `line_ns` does, each at
// `places[group]`, the group's place in the file, its code and message set
// here. A group without a place in `places` is skipped. Allocates.
void warn_unservable_groups(const CompiledChannel& channel,
                            const FrameProtocol& protocol,
                            std::span<const conf::Diagnostic> places,
                            conf::Diagnostics& out);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_PACING_WARNINGS_H
