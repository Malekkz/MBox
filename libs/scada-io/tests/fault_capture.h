// What scada-io-counted can find, from inside its own process, about a minor
// fault of its scan thread in the counted cycles (#557, D-357). Test code only:
// no perf, no userfaultfd, no privilege and nothing written outside the
// process. The scan thread itself does none of it: these functions run on
// the program's own reporter thread and on main.
//
// Two snapshots of the process's mappings, one when counting is armed and
// one when the counted cycles are reached: each mapping of /proc/self/maps,
// its Rss and Locked from /proc/self/smaps, and which of its pages are
// present (/proc/self/pagemap; an unprivileged reader sees the present bit,
// with the frame number zeroed). PROT_NONE reserves are not walked. The
// walks take the process's mmap_lock for reading, which can delay a fault of
// the scan thread but cannot cause one, so they are done only twice.
//
// Between them, a tick every 20 ms keeps the scan thread's own minor faults
// (/proc/self/task/<tid>/stat) and the kernel's page migration, compaction,
// transparent huge page and NUMA hinting counters (/proc/vmstat), so that a
// fault can be placed in time beside what the kernel did then.
//
// The source's signature (the systems review of the #557 plan): a page that
// became present, or a mapping created or re-created in the window, names
// it (rare code or data, a stack page past the prefault, a region the tag
// library maps); a fault with neither is a page the kernel changed under the
// process, a migration or a huge page collapse, which the vmstat ticks show.

#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

namespace scada::io::counted {

// One mapping of /proc/self/maps, with what the snapshot read of it.
struct Mapping {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::string perms;  // as maps writes them, e.g. "r-xp"
    std::uint64_t offset = 0;
    std::string path;  // empty for an anonymous mapping
    std::uint64_t rss_kb = 0;
    std::uint64_t locked_kb = 0;
    bool walked = false;  // false for a PROT_NONE reserve or a failed read
    std::vector<bool> present;  // by page, when walked
};

struct Snapshot {
    bool taken = false;
    std::int64_t at_ns = 0;         // CLOCK_MONOTONIC
    std::uint64_t cycles = 0;       // counted cycles when it was taken
    std::uint64_t scan_minflt = 0;  // the scan thread's own, then
    std::uint64_t scan_sp = 0;      // its stack pointer, 0 if unread
    std::vector<Mapping> mappings;
    // Each thread's name and stack pointer, where it could be read: a
    // mapping that holds one is labelled as that thread's stack.
    std::vector<std::pair<std::string, std::uint64_t>> thread_stack_pointers;
};

// One 20 ms tick: the scan thread's minor faults and the kernel's counters.
struct Tick {
    std::int64_t at_ns = 0;
    std::uint64_t cycles = 0;
    std::uint64_t scan_minflt = 0;
    std::vector<std::uint64_t> vmstat;  // in the order of vmstat_names()
};

// The id of the thread named `name` in this process, or 0 if none is.
int find_thread(const std::string& name);

// The thread's own minor faults so far, from its stat file; false if it
// cannot be read.
bool thread_minflt(int tid, std::uint64_t& minflt);

// The snapshot of this process's mappings, with the scan thread's faults
// and stack pointer (/proc/self/task/<tid>/syscall) at the time.
Snapshot take_snapshot(int scan_tid, std::uint64_t cycles);

// The /proc/vmstat counters a tick keeps, those of this kernel among:
// pgmigrate_success, compact_*, thp_collapse_alloc, thp_split_pmd and
// numa_hint_faults.
const std::vector<std::string>& vmstat_names();

Tick take_tick(int scan_tid, std::uint64_t cycles);

// The four kernel settings that decide whether the kernel may change a
// locked page under the process, as one line: read only, never written.
std::string kernel_settings();

// Writes `minflt-source:` lines: what changed between the snapshots, the
// scan thread's stack, and the ticks around each change of its faults.
// `window_first` is the scan thread's faults at its first armed sleep.
void report(std::ostream& out, const Snapshot& armed, const Snapshot& reached,
            const std::vector<Tick>& ticks, std::uint64_t window_first,
            std::uint64_t window_faults);

}  // namespace scada::io::counted
