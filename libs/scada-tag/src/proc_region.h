#ifndef SCADA_TAG_PROC_REGION_H
#define SCADA_TAG_PROC_REGION_H

// The `proc.<process>` region (docs/contracts/tag-database.md, section 10):
// the side of the process that owns it, and the side of a process that
// watches it. Private to libscada-tag.

#include "layout.h"
#include "region_file.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/liveness.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace scada::tag {

// What identifies the `proc` region of one process in one generation.
struct ProcRegionParameters {
    std::string process;  // validated process name
    std::uint16_t process_index = 0;
    std::uint64_t generation = 0;
    std::size_t queue_count = 0;  // queues of the generation
    std::uint32_t uid = 0;        // user the process runs as
};

// What the owner of a `proc` region recorded about its late heartbeats
// (section 10.1).
struct LateBeats {
    std::uint32_t count = 0;  // wraps modulo 2^32
    std::int64_t longest_gap_ns = 0;
    std::int64_t last_late_mono_ns = 0;
};

// The RegionIdentity of that region.
[[nodiscard]] RegionIdentity proc_region_identity(
    const ProcRegionParameters& parameters) noexcept;

// The `proc` region of the calling process, mapped read-write and locked
// (section 10: an exclusive lock for the whole life of the process). Move-only;
// destroying it releases the lock and the mapping, and leaves the file.
class OwnProcRegion {
public:
    // Holds no region.
    OwnProcRegion() noexcept = default;

    // Attaches to the region in the generation directory open as `dir_fd`
    // (section 11.2, step 3 and the lock of step 4):
    // - a region that exists with the right owner, size and header and is
    //   ready is reused;
    // - an entry of that name owned by `parameters.uid` that is not such a
    //   region is removed and the region is created;
    // - an absent region is created (section 3.2), after the caller's stale
    //   temporary files were removed.
    // The state is STARTING afterwards and the process id is the caller's.
    // The cursors of a new region are 0.
    //
    // ALREADY_EXISTS if another process holds the lock (the process name is
    // already attached); PERMISSION_DENIED if the entry belongs to another
    // user; RESOURCE_EXHAUSTED if the file system has no room; IO_ERROR
    // otherwise. On an error `detail` says what was found.
    [[nodiscard]] static Result<OwnProcRegion> attach(
        int dir_fd, const ProcRegionParameters& parameters,
        std::string& detail);

    // True if a region is held.
    [[nodiscard]] bool valid() const noexcept { return memory_.valid(); }

    // True if `attach` found the region and reused it.
    [[nodiscard]] bool reused() const noexcept { return reused_; }

    // Sets the timeout a heartbeat gap is compared with to count a late
    // heartbeat (section 10.1); 0, the start value, counts none. Call it
    // before the first heartbeat, from the thread that attached.
    void count_late_after(std::uint32_t heartbeat_timeout_ms) noexcept;

    // Writes the first heartbeat of this life of the process, taken at
    // `mono_ns` (CLOCK_MONOTONIC), whatever time the region held: the gap
    // since a previous life is a restart, not a late heartbeat, and is not
    // counted. Called once by attach, before the state is RUNNING.
    // Precondition: `valid()`.
    void first_heartbeat(std::int64_t mono_ns) noexcept;

    // Counts this life in `starts` (section 10.1): lives of the process that
    // reached RUNNING in this region. Called once by attach, at step 6, just
    // before the state is RUNNING, so that a failed attach counts nothing;
    // the release store of RUNNING publishes it. Never reset within a
    // region. Precondition: `valid()`.
    void count_start() noexcept;

    // Writes one heartbeat taken at `mono_ns` (CLOCK_MONOTONIC). Safe from
    // several threads (contract 13.2): no count is lost, and the published
    // time never goes back; a time not newer than the published one is not
    // published. The thread that publishes a time owns the gap since the
    // time before it: it updates the longest gap and, for a gap strictly
    // longer than the timeout of `count_late_after`, counts a late
    // heartbeat. Lock-free; a retry happens only when another thread of
    // this process published meanwhile. Precondition: `valid()`.
    SCADA_RT void heartbeat(std::int64_t mono_ns) noexcept;

    // Brings the region into memory (see MappedRegion::prefault).
    [[nodiscard]] Status prefault() const noexcept {
        return memory_.prefault();
    }

    // The mapped bytes of the region, for `proc_liveness`; empty if no
    // region is held. Valid as long as this object holds the region.
    SCADA_RT [[nodiscard]] std::span<std::byte> bytes() const noexcept {
        return memory_.bytes();
    }

    // Sets the state other processes see. Precondition: `valid()`.
    SCADA_RT void set_state(ProcessState state) noexcept;

    // Increments `cycle_seq` (section 10) and returns the word to wake.
    // Safe from several threads: no increment is lost. Precondition:
    // `valid()`.
    SCADA_RT const std::uint32_t* advance_cycle() noexcept;

private:
    OwnProcRegion(Fd file, MappedRegion memory, bool reused) noexcept;

    [[nodiscard]] ProcHeader& header() const noexcept;

    Fd file_;  // holds the lock
    MappedRegion memory_;
    bool reused_ = false;
    // Written before the first heartbeat, read by heartbeats after it.
    std::uint64_t late_after_ns_ = 0;
};

// A reading of CLOCK_MONOTONIC in ns, taken again by a liveness check
// (section 10.1, #118). `monotonic_ns` in the library; tests give a fake.
using MonoClock = std::int64_t (*)() noexcept;

// Evaluates the second and third rule of section 10.1 on `region`, the
// mapped `proc` region of a process that passed the checks of section 3.1,
// at the time `now_mono_ns` (CLOCK_MONOTONIC): NOT_RUNNING, HEARTBEAT_STALE
// or NONE. A heartbeat exactly as old as the timeout is not yet stale. One
// newer than `now_mono_ns` is fresh up to the timeout ahead of it; one
// further ahead is judged against a second reading of `clock`, since the
// caller may have been delayed after reading `now_mono_ns`, and is stale
// only if it is still more than the timeout ahead of that reading (section
// 10.1, D-247). REGION_MISSING if `region` is too small to be a `proc`
// region, which includes an empty span.
SCADA_RT [[nodiscard]] DownReason proc_liveness(
    std::span<std::byte> region, std::uint32_t heartbeat_timeout_ms,
    std::int64_t now_mono_ns, MonoClock clock = &monotonic_ns) noexcept;

// The fields of a `proc` region as a watcher reads them, each on its own.
struct ProcFields {
    std::uint64_t heartbeat = 0;
    std::int64_t heartbeat_mono_ns = 0;
    std::uint32_t pid = 0;
    std::uint32_t state = 0;  // as stored; may be no ProcessState
    std::uint32_t cycle_seq = 0;
};

// The fields of `region`, the mapped `proc` region of a process, or
// nothing if `region` is too small to be one (an empty span too). Each
// field is read with `load_shared`; together they need not belong to one
// heartbeat.
SCADA_RT [[nodiscard]] std::optional<ProcFields> read_proc_fields(
    std::span<std::byte> region) noexcept;

// The `cycle_seq` field of `region`, the mapped `proc` region of a process,
// or null if `region` is too small to be one (an empty span too). The
// pointer is valid as long as the mapping is; the field is read with
// `load_shared` only.
SCADA_RT [[nodiscard]] std::uint32_t* cycle_field(
    std::span<std::byte> region) noexcept;

// Watches the `proc` region of another process, mapped read-only. The
// mapping is kept between calls and replaced when the name refers to another
// file.
class ProcProbe {
public:
    // Evaluates the first three rules of section 10.1 for the process whose
    // region is described by `parameters`, in the generation directory open
    // as `dir_fd`, at the time `now_mono_ns` (CLOCK_MONOTONIC). A heartbeat
    // newer than `now_mono_ns` is judged as `proc_liveness` judges it, with
    // `clock` read again when it lies more than the timeout ahead.
    //
    // A region that is absent or fails a check of section 3.1 is reported
    // as REGION_MISSING; it is looked for again at the next call. So is one
    // whose mapping is refused (section 3.3), which `refused_errno` then
    // tells apart: the down flag does not change for it (D-271).
    [[nodiscard]] DownReason observe(int dir_fd,
                                     const ProcRegionParameters& parameters,
                                     std::uint32_t heartbeat_timeout_ms,
                                     std::int64_t now_mono_ns,
                                     MonoClock clock = &monotonic_ns);

    // The late-heartbeat fields of the region `observe` mapped last, or
    // nothing while it maps none.
    [[nodiscard]] std::optional<LateBeats> late_beats() const noexcept;

    // `starts_of` the region `observe` mapped last, or nothing while it
    // maps none.
    [[nodiscard]] std::optional<std::uint32_t> starts() const noexcept;

    // The errno of the refusal (section 3.3: `open_region`'s `os_error`)
    // of the latest `observe`, or 0 if its look was none (D-271).
    [[nodiscard]] int refused_errno() const noexcept { return refused_errno_; }

    // How many times `observe` has mapped a region: a new value means a
    // new file, whose counts do not continue the old ones.
    [[nodiscard]] std::uint64_t mappings() const noexcept { return mappings_; }

    // The region `observe` mapped last, read-only, or an empty span while
    // it maps none. Valid until the next call of `observe`.
    [[nodiscard]] std::span<std::byte> bytes() const noexcept {
        return region_.has_value() ? region_->memory.bytes()
                                   : std::span<std::byte>{};
    }

private:
    std::optional<OpenedRegion> region_;
    std::uint64_t mappings_ = 0;
    int refused_errno_ = 0;
};

// The `starts` field of `region`, the mapped `proc` region of a process,
// read after its state, or nothing if the region is too small to be one or
// its state is not RUNNING: a RUNNING state seen with acquire implies the
// count of that life (section 10.1). For diagnosis only. The value is input:
// the owner writes it.
[[nodiscard]] std::optional<std::uint32_t> starts_of(
    std::span<std::byte> region) noexcept;

// The late-heartbeat fields of `region`, the mapped `proc` region of a
// process, or nothing if it is too small to be one. For diagnosis only
// (section 10.1). The values are input: the owner writes them.
[[nodiscard]] std::optional<LateBeats> late_beats_of(
    std::span<std::byte> region) noexcept;

}  // namespace scada::tag

#endif  // SCADA_TAG_PROC_REGION_H
