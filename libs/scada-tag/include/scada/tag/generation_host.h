#ifndef SCADA_TAG_GENERATION_HOST_H
#define SCADA_TAG_GENERATION_HOST_H

// The side of scada-tagd in the tag database
// (docs/contracts/tag-database.md, sections 3, 10 and 11.1): it creates or
// reuses the generation, owns `header` and `proc.tagd`, checks the liveness
// of every process and keeps the generation directory clean.
//
// Only scada-tagd uses this header. It lives in libscada-tag because the
// binary layout is private to this library (decision D-25).

#include "scada/common/result.h"
#include "scada/tag/liveness.h"
#include "scada/tag/tag_set.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::tag {

// The file system calls of the retain writer (private to libscada-tag).
class RetainFileOps;

// Defaults of the contract, section 3.
inline constexpr std::string_view DEFAULT_BASE_DIR = "/dev/shm/scada";

// The process name of scada-tagd in the tag set; its region is `proc.tagd`
// (section 10.1).
inline constexpr std::string_view TAGD_PROCESS_NAME = "tagd";

// The default retain interval and directory (section 12).
inline constexpr std::uint32_t DEFAULT_RETAIN_INTERVAL_MS = 5000;
inline constexpr std::string_view DEFAULT_RETAIN_DIR_PATH =
    "/var/lib/scada/retain";

// The default of HostOptions::clock_wait_ms, and its largest value, in ms.
inline constexpr std::uint32_t DEFAULT_CLOCK_WAIT_MS = 30'000;
// The largest value: the service unit gives a start 90 s (TimeoutStartSec
// of scada-tagd's drop-in), and the rest of a start must fit after it.
inline constexpr std::uint32_t MAX_CLOCK_WAIT_MS = 60'000;

struct HostOptions {
    // The database directory. It must exist, created by the platform
    // (section 3.1).
    std::string base_dir{DEFAULT_BASE_DIR};
    // The user id scada-tagd runs as: the owner the base directory must
    // have, and the uid of the process `tagd` in the tag set.
    std::uint32_t tagd_uid = 0;
    // The directory of the retained values (section 12). It must exist,
    // owned by `tagd_uid` with mode 2750. Empty: no value is persisted;
    // retired generations are still finished and removed.
    std::string retain_dir;
    // Values that changed are written at most this often, in ms (section
    // 12); a RETAIN_NOW tag is written at the next check after its change.
    std::uint32_t retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS;
    // Tests only: the file system calls of the retain writer, borrowed for
    // the life of the host. Null: the operating system's.
    RetainFileOps* retain_file_ops = nullptr;
    // Contract 1.2, section 3.4 (decision D-171): at its first start in a
    // boot (no alive file of this boot in the retain directory), with the
    // clock not synchronised, `start` waits at most this long, in ms, for
    // the clock to be synchronised before it reuses or creates a
    // generation, so that no process restores before the age of its values
    // can be told. 0: no wait. Without a retain directory it never waits.
    // scada-tagd passes its --clock-wait-ms, DEFAULT_CLOCK_WAIT_MS unless
    // given; a value above MAX_CLOCK_WAIT_MS is taken as it. A generation
    // already in the base directory says scada-tagd ran in this boot, which
    // `/dev/shm` does not outlive: no wait then either.
    std::uint32_t clock_wait_ms = 0;
    // Waits at most `timeout_ns` (> 0) between two looks at the clock while
    // `start` waits for it; true if scada-tagd was asked to stop, which ends
    // the wait and `start` (HostStartFailure::STOPPED). Unset: a plain
    // sleep that nothing ends. scada-tagd waits on its stop signals.
    std::function<bool(std::int64_t timeout_ns)> clock_wait_pause = nullptr;
    // Tests only: the period of the alive file in ns; 0: ALIVE_PERIOD_NS.
    std::int64_t alive_period_ns = 0;
    // Tests only: called by `set_config` after each of its writes, with the
    // number of the write, from 1 (decision D-232). Unset: nothing.
    std::function<void(std::uint32_t write)> after_config_write = nullptr;
};

// How often `start` looks at the clock while it waits, in ns.
inline constexpr std::int64_t CLOCK_WAIT_POLL_NS = 100'000'000;

// What `start` did about the clock (HostOptions::clock_wait_ms).
struct ClockWait {
    bool waited = false;   // it waited: first start in a boot, not synchronised
    bool synced = false;   // the clock was synchronised when the wait ended
    bool stopped = false;  // a stop ended the wait
    // The time waited, in ms, on CLOCK_MONOTONIC (RetainFileOps::now_mono_ns),
    // at most the bound.
    std::int64_t waited_ms = 0;
};

// Why `GenerationHost::start` failed.
enum class HostStartFailure : std::uint8_t {
    NONE,
    RETAIN_DIRECTORY,  // the retain directory is missing or not usable
    STOPPED,  // asked to stop while it waited for the clock; nothing created
    OTHER,
};

// How long a retired generation may keep scada-tagd waiting for its
// processes to leave before it is removed anyway, in ms (section 11.3).
inline constexpr std::uint32_t RETIRED_GENERATION_TIMEOUT_MS = 30'000;

// A process whose `down` flag changed at a liveness check.
struct ProcessChange {
    std::string process;
    // Why it is down now; NONE if it is no longer down.
    DownReason reason = DownReason::NONE;
};

// An entry of the generation directory that the header does not list, or
// that belongs to the wrong user (section 3.1).
struct SweptEntry {
    // The name as found in the directory. It is outside input: any bytes
    // but '/' and NUL, up to 255 of them.
    std::string name;
    // False if it could not be removed. Such an entry is reported once, not
    // at every check.
    bool removed = false;
};

// Late heartbeats a process recorded itself (section 10.1): heartbeats
// that came strictly more than its timeout after the one before, so that
// readers saw it down, possibly between two liveness checks. For diagnosis
// only. The figures are input: the process writes them.
struct LateHeartbeats {
    std::string process;
    // Late heartbeats since the previous check, or, with `baseline`, the
    // whole count found at the first look at this region.
    std::uint32_t added = 0;
    std::uint32_t total = 0;             // since the region was created; wraps
    std::int64_t longest_gap_ns = 0;     // between any two heartbeats
    std::int64_t last_late_mono_ns = 0;  // CLOCK_MONOTONIC; end of the gap
    bool baseline = false;
};

// A retain file written (section 12).
struct RetainWrite {
    std::string owner;
    std::size_t values = 0;
    // True if the file marks that the owner left a retired generation
    // (decision D-45).
    bool final = false;
};

// What a retain problem is; each has a log record of its own (decision
// D-59).
enum class RetainProblemKind : std::uint8_t {
    FILE_REJECTED,    // a retain file failed its checks and was ignored
    WRITE_FAILED,     // a retain file, or the directory, could not be written
    WRITER_BOUND,     // the writer did not finish within RETAIN_WAIT_LIMIT
    UNSAVED_AT_EXIT,  // values of an owner not on disk at the stop
    // Not every retain file could be read for the tags that moved to owners
    // that have not attached; files of gone owners are kept (review B5).
    ADOPTION_INCOMPLETE,
    // A change of a RETAIN_NOW tag took longer than 1 s to reach the disk
    // (decision D-62): the writes took longer than their budget of 200 ms.
    // Once per owner until a later one is within the bound.
    RETAIN_NOW_LATE,
    // The alive file could not be written (decision D-171): tried again a
    // period later, never fatal. Once until a write succeeds.
    ALIVE_WRITE_FAILED,
    // The alive file was still being written when a stop reached
    // RETAIN_WAIT_LIMIT, the owner files being on disk: the alive file
    // before it stays, with older stamps (decision D-171).
    ALIVE_UNSAVED_AT_EXIT,
    // A value taken for an owner that has not attached, where the retain
    // files held the tag differently and none was provably later than every
    // other (decision D-279): the own file's value was kept, or without
    // one the most recently written file's. Once per tag and generation.
    AMBIGUOUS_RESTORE,
};

// AMBIGUOUS_RESTORE only (decision D-279): the tag, and for the value kept
// and for one not taken, the value as text, the file and its stamp. File
// names are outside input: any bytes but '/' and NUL.
struct AmbiguousRestore {
    std::string tag;
    std::string kept_value;
    std::string kept_file;
    std::string kept_stamp;
    std::string other_value;
    std::string other_file;
    std::string other_stamp;
};

// A retain file that was ignored because it failed its checks, or one that
// could not be written. Reported once until the problem goes away.
struct RetainProblem {
    // The file name or the owner. Outside input for a file name: any
    // bytes but '/' and NUL.
    std::string subject;
    std::string detail;
    RetainProblemKind kind = RetainProblemKind::FILE_REJECTED;
    // UNSAVED_AT_EXIT only: the owners whose changes are not on disk,
    // comma-separated, and, when a file was still being written, the
    // written_time_ns of the file of that owner that stays (review N7).
    std::string unsaved_owners;  // cut to fit a log value, ending in "..."
    std::string kept_written_time_ns;
    std::size_t unsaved_count = 0;  // every owner, also those cut
    AmbiguousRestore ambiguous{};   // AMBIGUOUS_RESTORE only
};

// Records a producer posted in a retired generation that its consumer did
// not take before the generation was removed (decision D-54). From the
// queue's `write_seq` and the consumer's cursor, which those processes
// write: input.
struct UnconsumedQueue {
    // Empty for the one entry of a generation whose header cannot be read:
    // its queues are not known.
    std::string queue;
    // An events queue: its records are audit records.
    bool events = false;
    // False if the count cannot be told: the region or the cursor cannot be
    // read, the pair is not valid (a stopped queue, the all-ones cursor of
    // a replaced file), or the generation was abandoned, not removed.
    bool known = false;
    // Known: the positions [first, end) were not taken, `records` of them.
    // A position is an event's `seq` and the low part of a request id.
    std::uint64_t first = 0;
    std::uint64_t end = 0;
    std::uint64_t records = 0;
};

// A retired generation that scada-tagd finished with (section 11.3, step
// 3).
struct RetiredGeneration {
    std::uint64_t generation = 0;
    // False if something of it stays; tried again at the next check, and
    // reported again only once it is gone.
    bool removed = false;
    // True if it was removed because RETIRED_GENERATION_TIMEOUT_MS passed,
    // not because every process had left.
    bool timed_out = false;
    // On a timeout: the processes that still held the lock of their `proc`
    // region, as "<process> (pid <pid>)". Their values were written, but
    // not marked FINAL.
    std::vector<std::string> still_attached;
    // True if it could not be removed by twice the timeout: it is no
    // longer tried and stays until the next boot (section 3.3). For a
    // generation that was kept, twice the timeout counts from the release
    // of its last lock (D-304).
    bool abandoned = false;
    // A generation whose header has another layout version that is still
    // locked RETIRED_GENERATION_TIMEOUT_MS after it was retired: kept, not
    // removed, until its last `proc` lock is released (#234, D-304).
    // Reported once per life of scada-tagd, at the timeout; `removed`,
    // `timed_out` and `still_attached` are then false and empty, and
    // `holders` names its processes.
    bool kept = false;
    // Its header's layout version, for a kept generation and for the
    // removal of one that was kept.
    std::uint32_t layout_version = 0;
    // For a kept generation: the processes holding the lock of their
    // `proc` region, by the name after `proc.` (outside input), and those
    // whose lock could not be tried (`lock_unknown`), which count as
    // holding it (D-45). Never read from its header: no pid.
    struct Holder {
        std::string process;
        bool lock_unknown = false;
    };
    std::vector<Holder> holders;
    // True for the removal of a generation that was kept: its processes
    // left, and the timeout did not remove it.
    bool was_kept = false;
    // When it was removed, or abandoned: the queues that still held
    // records, and those whose count is unknown. An empty queue is not
    // listed.
    std::vector<UnconsumedQueue> unconsumed;
};

// Lives a process started in its region since the previous sample, from
// the `starts` count of its `proc` region (section 10.1). A process that
// restarts into its reused region between two checks is otherwise not seen
// by them. For diagnosis only. The figures are input: the process writes
// them, and a life of a library before contract 0.14 counts nothing, so
// they are a lower bound.
struct Restarts {
    std::string process;
    // Lives started since the previous sample, at least 1.
    std::uint32_t added = 0;
    // Of those, the lives no check saw as down and up again: `added` minus
    // the checks since the previous sample that found the process up after
    // it was down, at least 0. A lower bound: a heartbeat that came back
    // without a restart is such a check too.
    std::uint32_t unseen = 0;
    std::uint32_t total = 0;  // since the region was created; wraps
};

// What changed about a reliable queue at a liveness check (issue #53).
enum class QueueEvent : std::uint8_t {
    // Its consumer's cursor and its `write_seq` became a pair out of range
    // (section 9.2). Such a queue is stopped: its consumer gets
    // SCADA_E_LAYOUT and its producer SCADA_E_PEER_DOWN.
    BROKEN,
    // A broken queue's pair is in range again.
    NO_LONGER_BROKEN,
    // An events or command queue has had no usable file at two checks in a
    // row while its producer was not down. A producer creates its queue
    // files when it attaches, so the file was removed or damaged.
    MISSING,
    // A queue reported MISSING has a usable file again.
    FOUND,
    // The queue's file is another one than at the previous check: its
    // producer created it anew inside the generation (issue #53).
    // Records that were in the old file and that its consumer had not
    // taken are lost unless the consumer still holds the old file.
    RECREATED,
    // In the same file, `write_seq` is below the value of the previous
    // check (decision D-51): the file was damaged or a second producer
    // writes it, and ids may repeat. `old_write_seq` is the earlier value.
    WRITE_SEQ_FELL,
};

// A reliable queue whose state changed at a liveness check. The values are
// input: the producer and the consumer write them.
struct QueueChange {
    std::string queue;
    QueueEvent event = QueueEvent::BROKEN;
    // BROKEN and NO_LONGER_BROKEN: the values that were judged.
    std::uint64_t cursor = 0;
    std::uint64_t write_seq = 0;
    std::uint32_t capacity = 0;
    // BROKEN: the cursor is the all-ones value a consumer stores when it
    // found the queue file replaced inside the generation (decision D-40).
    bool replaced = false;
    // RECREATED: the new file's base, if its creator set one; the
    // `write_seq` scada-tagd saw in the old file at its last check of it
    // (`old_write_seq`), and the consumer's cursor at that check, if it was
    // readable then (`cursor_known`, `cursor`); `write_seq` is the new
    // file's.
    std::optional<std::uint64_t> base_seq = std::nullopt;
    std::uint64_t old_write_seq = 0;
    bool cursor_known = false;
};

// The ids of the old file that a RECREATED change may have lost: from the
// consumer's cursor at the last check of the old file up to the new base,
// which is above every id the old file gave (decision D-49). `bounded` is
// false without a base or with a base below the old `write_seq` (the queue
// then stops): nothing bounds the posts after that check, and `until` is
// the largest of base, old `write_seq` and `from`. Never inverted.
struct LostIds {
    std::uint64_t from = 0;
    std::uint64_t until = 0;
    bool bounded = false;
};
[[nodiscard]] LostIds lost_ids(const QueueChange& change) noexcept;

// What one liveness check changed.
// A region of another process that scada-tagd could not map (tag database
// contract 3.3; D-271).
struct RegionRefusal {
    std::uint64_t generation = 0;
    std::uint8_t kind = 0;    // SCADA_REGION_* of scada_tag.h
    std::uint16_t index = 0;  // process index, queue id or owner index
    int error = 0;            // the errno of the refusal
    // Its file name in the generation directory and the process that
    // writes it, from the header: for the operator, who must know which
    // process reads as down (review of PR 355). Empty if unknown.
    std::string name;
    std::string process;
};

// The regions of other processes scada-tagd could not map at their latest
// look (D-271): its `proc` probes, the queues it watches and the regions
// its retain keeper reads, in the current and the retired generations.
struct RegionsRefused {
    // How many, each region once however many parts look at it: the value
    // of `sys.proc.tagd.regions_refused` (configuration schemas 12.5).
    std::uint64_t now = 0;
    // `now` is higher than at the previous check.
    bool rose = false;
    // One of them, while `now` is not 0.
    RegionRefusal example;
};

// A process that holds the lock on its `proc` region in a generation whose
// header has another layout version (#234, decision D-300). scada-tagd
// cannot set such a generation RETIRING, so the process keeps running
// there, outputs included, until it is stopped: the upgrade step that stops
// every service was skipped.
struct ForeignAttached {
    std::uint64_t generation = 0;
    std::uint32_t layout_version = 0;
    // Its name from the directory entry `proc.<name>`: outside input.
    std::string process;
    // Not found at the previous check: this check is the first to see it.
    bool first_seen = false;
    // Its lock could not be tried at all, which counts as held (D-45,
    // D-304): the process may be gone.
    bool lock_unknown = false;
};

struct CheckReport {
    std::vector<ProcessChange> changes;
    std::vector<SweptEntry> swept;
    std::vector<LateHeartbeats> late;
    std::vector<RetainWrite> retain_written;
    std::vector<RetainProblem> retain_problems;
    // True if a wait for the writer of retain files reached its bound of
    // 5 s (decision D-59): a write is still in flight, possibly in a hung
    // fsync. At a stop the process must then end without joining it.
    bool retain_writer_bound_reached = false;
    std::vector<RetiredGeneration> retired;
    // Retain files of owners that are in no generation any more, removed
    // once every owner of the current generation has a file and no
    // generation is retired (decision D-45). Names found in the
    // directory: outside input.
    std::vector<std::string> retain_files_removed;
    std::vector<Restarts> restarts;
    std::vector<QueueChange> queues;
    // Only at the first check of a new generation: the processes that have
    // no usable region yet (DownReason::REGION_MISSING), in process index
    // order. Their `down` flag starts at 1 and stays, so they are not in
    // `changes`; this is their one trace (issue #60). Empty at every later
    // check and in a reused generation.
    std::vector<std::string> not_attached;
    // True if the check ran out of memory and stopped (decision D-262):
    // nothing else in this report is complete. A process whose `down`
    // flag it did not get to change is found by the next check.
    bool out_of_memory = false;
    // Retain watches that a generation change could not make for want of
    // memory since start, each tried again at every check until made, and
    // those that could not even be kept for that (decision D-262).
    std::uint64_t retain_watch_failures = 0;
    std::uint64_t retain_watch_failures_lost = 0;
    RegionsRefused regions_refused;
    // Every process attached to a generation of another layout version at
    // this check, by generation and name (D-300). A generation that this
    // check could not look at keeps what the previous check found in it
    // (D-304). Its size is `sys.proc.tagd.foreign_layout_processes`.
    std::vector<ForeignAttached> foreign_attached;
};

// One running generation, as scada-tagd holds it. Move-only. Destroying it
// releases the mappings and the locks; the generation and its files stay,
// so that a restart of scada-tagd does not disturb the data plane.
class GenerationHost {
public:
    // Starts as section 11.1 describes:
    // 1. Checks the base directory (section 3.1) and takes an exclusive
    //    lock on it, so that two instances cannot run on one database.
    // 2. Reuses the generation `current` points to if its `header` is ready
    //    and RUNNING, has the layout version and config hash of `tag_set`,
    //    and equals byte for byte the header this library builds for
    //    `tag_set`.
    // 3. Otherwise removes every other generation directory in which no
    //    process holds the lock on its `proc` region, checks that the file
    //    system has room for all regions, creates the next generation with
    //    its `header`, in which every process but `tagd` is down, switches
    //    `current` to it, and sets the state of the generation `current`
    //    pointed to before to RETIRING. A reused generation keeps the
    //    `down` flags it has.
    // 4. Attaches `proc.tagd`, sets it RUNNING and writes the first
    //    heartbeat.
    //
    // `tag_set` must hold a process named `tagd` with the uid
    // `options.tagd_uid`.
    //
    // INVALID_ARGUMENT and the other codes of `validate` for a tag set that
    // is not valid or has no such process; NOT_FOUND or PERMISSION_DENIED
    // for the base directory; ALREADY_EXISTS if another instance runs;
    // RESOURCE_EXHAUSTED if the file system has no room or memory runs
    // out; IO_ERROR otherwise. On an error `detail` says what failed. No
    // exception leaves it. Out of memory before `current` is switched,
    // nothing new stays; after it, a whole generation stays that the next
    // start reuses (decision D-262).
    [[nodiscard]] static Result<GenerationHost> start(
        const TagSet& tag_set, const HostOptions& options, std::string& detail);
    // The same, and on an error `failure` says whether the retain directory
    // was the cause (a log record of its own, decision D-59).
    [[nodiscard]] static Result<GenerationHost> start(
        const TagSet& tag_set, const HostOptions& options, std::string& detail,
        HostStartFailure& failure);

    ~GenerationHost();
    GenerationHost(GenerationHost&&) noexcept;
    GenerationHost& operator=(GenerationHost&&) noexcept;
    GenerationHost(const GenerationHost&) = delete;
    GenerationHost& operator=(const GenerationHost&) = delete;

    // The generation change of section 11.3, step 1, while this host runs
    // (configuration schemas 13.5 G2; decision D-228): checks `tag_set` as
    // `start` does, checks that the file system has room for the new
    // generation beside the ones there, creates the next generation (every
    // process but `tagd` down), attaches `proc.tagd` and the owner `tagd`
    // there, and only then switches `current` to it, the point of no return.
    // Then sets the old header RETIRING, sets the old `proc.tagd` STOPPING
    // and releases it, and watches the old generation as retired: `check`
    // finishes and removes it (section 11.3, step 3). From then on this
    // object is the host of the new generation: `generation()`, `check`,
    // `set_config` and the rest act on it, and `notes()` lists what the
    // change did.
    //
    // On an error this host and its generation are unchanged, `current`
    // still names it, and nothing of the new generation stays.
    // INVALID_ARGUMENT and the other codes of `validate` for a tag set that
    // is not valid or has no process `tagd` with this host's uid;
    // RESOURCE_EXHAUSTED if the file system has no room, or memory runs out
    // before the switch; OUT_OF_RANGE if no generation number is left;
    // IO_ERROR otherwise. `detail` says what failed. No exception leaves
    // it, and nothing after the switch fails: a note that cannot be had
    // for want of memory is dropped (decision D-262).
    [[nodiscard]] Status change(const TagSet& tag_set, std::string& detail);

    // The number of the generation.
    [[nodiscard]] std::uint64_t generation() const noexcept;

    // True if `start` reused an existing generation.
    [[nodiscard]] bool reused() const noexcept;

    // What `start` found and did besides, one sentence each, for the log:
    // why a generation was not reused, which directories were removed or
    // could not be removed.
    [[nodiscard]] const std::vector<std::string>& notes() const noexcept;

    // What `start` did about the clock before it opened a generation.
    [[nodiscard]] const ClockWait& clock_wait() const noexcept;

    // How often to call `check`, in ms (GlobalHeader.heartbeat_check_ms).
    [[nodiscard]] std::uint32_t heartbeat_check_ms() const noexcept;

    // The heartbeat timeout of the process `tagd`, in ms. `heartbeat` must
    // be called at least three times in that time (section 10.1).
    [[nodiscard]] std::uint32_t heartbeat_timeout_ms() const noexcept;

    // Writes the heartbeat of `proc.tagd`, taken at `now_mono_ns`
    // (CLOCK_MONOTONIC). Call it from the main loop only: a hung main loop
    // must stop the heartbeat.
    void heartbeat(std::int64_t now_mono_ns) noexcept;

    // One liveness check at `now_mono_ns` (CLOCK_MONOTONIC), section 10.1:
    // sets `down` in the process table for every process that is down and
    // clears it for every process that is not, reads the late heartbeats
    // every process recorded and the lives every other process started
    // since the previous check, applies the range rule of section 9.2 to
    // every queue whose region and consumer's `proc` region are both there,
    // then removes every entry of the generation directory that the header
    // does not list or whose owner is wrong (section 3.1). Returns what
    // changed. A queue is reported when it becomes broken, when it is no
    // longer broken, when an events or command queue file has been missing
    // at two checks in a row while its producer was not down, and when it
    // is there again; not at every check. The first check of a new
    // generation also lists the processes that have not attached yet.
    //
    // A temporary file `.tmp.<region>.<pid>` of a listed region, owned by
    // the user of that region, is a region being created and stays.
    //
    // Then, with a retain directory, reads the RETAIN tags of the
    // generation and writes the retain file of every owner whose values
    // changed: at the first check after a change of a RETAIN_NOW tag,
    // otherwise once `retain_interval_ms` passed since its last write
    // (section 12). A record counts as a value if its quality is GOOD or
    // UNCERTAIN and it is not NOT_INIT; otherwise the value on file stays.
    //
    // Then finishes the retired generations (section 11.3, step 3;
    // decision D-45): once the process of an owner has left one (down by
    // section 10.1, or no longer holding the lock of its `proc` region),
    // reads that owner's RETAIN tags there and writes its retain file
    // marked FINAL; once every owner is done and no `proc` region is
    // locked, removes the generation. After RETIRED_GENERATION_TIMEOUT_MS
    // it does both whatever the processes do.
    //
    // No exception leaves it: out of memory, the report has only
    // `out_of_memory` and the retain watch counts set (decision D-262).
    [[nodiscard]] CheckReport check(std::int64_t now_mono_ns);

    // Writes the retain file of every owner whose values changed since its
    // last write, now (section 12: on clean shutdown). The retain watches a
    // change could not make for want of memory are made first (D-262).
    [[nodiscard]] CheckReport flush_retained();

    // The retain files are written by a thread of scada-tagd's own, so that
    // a slow fsync does not hold up the liveness checks (decision D-45); a
    // check reports the files that thread finished since the check before.
    // This waits until it has finished every file it was given and reports
    // them, and gives it nothing new.
    [[nodiscard]] CheckReport wait_retained_written();

    // The `down` flag of `process` as other processes see it, or nothing if
    // the tag set has no such process.
    [[nodiscard]] std::optional<bool> is_down(
        std::string_view process) const noexcept;

    // Writes scada-tagd's own report of a configuration (configuration
    // schemas 12.5, 13.5; decision D-232): `sys.proc.tagd.config_id` and
    // `sys.proc.tagd.config_state`, GOOD with LOCAL_TIME at one instant, as
    // the owner `tagd` writes them (sections 6.1, 8.1): a value that
    // changed gets one change entry, an unchanged one none. In the order of
    // #289: an id that changes is written 0 first, then the state, then the
    // new id; the same id gets the state alone. A reader that reads the id,
    // the state and the id again, and takes only two equal non-zero ids,
    // never pairs an id with another one's state. These two tags are the
    // only ones scada-tagd writes; no other tag can be reached through this
    // call. NOT_FOUND, writing nothing, if the tag set gives the owner
    // `tagd` neither tag; INVALID_ARGUMENT, writing nothing, for
    // `config_id` 0, which means "no report". Called from one thread only,
    // the one that runs the checks: it is the owner thread of `tagd`. Not
    // real-time; it neither allocates nor blocks.
    [[nodiscard]] Status set_config(std::uint64_t config_id,
                                    std::int64_t state) noexcept;

    // Marks scada-tagd as stopping in `proc.tagd` (a clean stop is seen at
    // once, section 10.1). The generation keeps running.
    void stop() noexcept;

    // The period at which `check` is called, in ns: the shortest time
    // between two writes of one owner's retain file is one second minus it
    // (decision D-62), so that a RETAIN_NOW change is on disk within 1 s.
    // Until it is called, the `heartbeat_check_ms` of the tag set.
    void set_check_period(std::int64_t period_ns) noexcept;

private:
    class Impl;
    explicit GenerationHost(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

}  // namespace scada::tag

#endif  // SCADA_TAG_GENERATION_HOST_H
