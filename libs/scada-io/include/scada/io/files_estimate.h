// The most file descriptors scada-io holds at once for a configuration
// (#107 107-e2b; the committee's rulings on the e2 plan and the e2b design).
// One function for both its users, so that they cannot disagree: the start
// and every later version (`IoHal::admit`, against RLIMIT_NOFILE) and the
// check mode's CW-1015 (against the unit's `nofile` in unit-limits.json).
// An upper bound, from the code: each term names where the descriptors are
// opened, and a test reads /proc/self/fd to hold the process under it.
#pragma once

#include "scada/driver/compiled.h"

#include <cstdint>

namespace scada::io {

// The descriptors held whatever the configuration (the e2b design, with each
// one named):
// - 3: standard input, output and error;
// - 1: journald's socket (the logger's sink, when JOURNAL_STREAM is set);
// - 1: the service manager's notify socket (NOTIFY_SOCKET);
// - 1: the signalfd of the stop signals;
// - 1: the inotify watch on the version store;
// - 2: the held expanded files (the running one, D-223, and the loader's);
// - 2: the tag database's base and generation directories;
// - 1: the own `proc` region, kept for its lock;
// - 6: the own owner regions of `io` and `io.scan` (tags, strings, changes);
// - 2: the scan thread's stop and begin eventfds;
// - 8: transients, opened and closed within one call on the main or the
//   loader thread, both at once at most: the version store's directory,
//   version directory, `versions/` and its listing (4), a zone file and
//   its base (2), a chip candidate during a gpio open (1), a peer region
//   looked at (1).
inline constexpr std::uint64_t FIXED_DESCRIPTORS = 28;

// Per command queue consumed: the tag database contract keeps up to 16
// files of one queue mapped (3.3, 9.2; D-49).
inline constexpr std::uint64_t QUEUE_FILES = 16;

// With command sources: the command thread's 3 eventfds and its wait set's.
inline constexpr std::uint64_t COMMAND_DESCRIPTORS = 4;

// The descriptor limit the units of this build install (LimitNOFILE; D-414),
// from the build's one table: what `scada-io --check` compares with
// (CW-1015). Not the limit of an installed unit, which a drop-in may raise:
// the start compares with the process's own RLIMIT_NOFILE.
inline constexpr std::uint64_t UNIT_FILES_LIMIT = SCADA_IO_UNIT_FILES_LIMIT;

struct FileEstimate {
    std::uint64_t fixed = FIXED_DESCRIPTORS;
    // The command sources' queues and threads, and one order link (a copy
    // of the outcome eventfd) per channel.
    std::uint64_t commands = 0;
    // The channels' own: gpio line requests and the chip, iio attributes,
    // the simulator state.
    std::uint64_t channels = 0;
};

// The sum of an estimate's parts: the descriptors compared with the limit.
[[nodiscard]] constexpr std::uint64_t total(
    const FileEstimate& estimate) noexcept {
    return estimate.fixed + estimate.commands + estimate.channels;
}

// The most `scada-io` holds while it serves `next`, having served `running`
// (null at its first version): every channel at the larger of its old and
// its new count, since a channel's old lines are released before its new
// ones are requested and a hand-over holds the chip besides (D-404, D-411);
// commands at the larger of both, since two command threads never coexist.
// Helper threads hold none (their mailbox is atomic), and the set retired
// during a rebuild holds none (its lines are released or kept, D-404). A
// channel not opened (disabled, or not run, DI 11.3) has none.
[[nodiscard]] FileEstimate estimate_files(const driver::CompiledConfig* running,
                                          const driver::CompiledConfig& next);

}  // namespace scada::io
