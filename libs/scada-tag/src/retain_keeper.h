#ifndef SCADA_TAG_RETAIN_KEEPER_H
#define SCADA_TAG_RETAIN_KEEPER_H

// The side of scada-tagd in retained values and retired generations
// (docs/contracts/tag-database.md, sections 11.3 and 12; decision D-45). It
// reads the RETAIN tags of the current generation with the read of section
// 6.2, without the owner-down overlay, has the retain files written by a
// thread of its own, and finishes the generations that were retired: a
// FINAL retain file for every owner once it left, then removal. Used by
// GenerationHost from the main loop of scada-tagd; only the writer thread
// runs beside it. Private to libscada-tag.

#include "alive_file.h"
#include "header_view.h"
#include "peer_regions.h"
#include "proc_region.h"
#include "retain_file.h"
#include "tag_record.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::tag {

// The shortest time between two attempts to write a retain file that could
// not be written, in ns.
inline constexpr std::int64_t RETAIN_RETRY_INTERVAL_NS = 1'000'000'000;

// The longest scada-tagd waits for the writer thread: at a stop, and at
// start before it removes a generation it finished. Below the 10 s of the
// service watchdog.
inline constexpr std::chrono::milliseconds RETAIN_WAIT_LIMIT{5000};

// The bound of contract 12 for a RETAIN_NOW change, from the change to its
// file on disk, in ns.
inline constexpr std::int64_t RETAIN_NOW_BOUND_NS = 1'000'000'000;
// W of decision D-62: the time one retain write, with the writes queued
// before it, may take for the bound to hold.
inline constexpr std::int64_t RETAIN_WRITE_BUDGET_NS = 200'000'000;

// K of decision D-62: the checks that must pass after a file of an owner
// was handed to the writer before the next one may be, when the checks come
// every `check_period_ns` (taken as 1 ns if not positive).
// K = max(1, floor((RETAIN_NOW_BOUND_NS - RETAIN_WRITE_BUDGET_NS) / P) - 1),
// so that K checks plus less than one period of lateness of a check, plus
// W, stay within the bound. Counting checks, not ns, keeps a check that
// wakes a little late from pushing a write a whole period later.
[[nodiscard]] constexpr std::int64_t checks_between_writes(
    std::int64_t check_period_ns) noexcept {
    const std::int64_t period = check_period_ns > 0 ? check_period_ns : 1;
    const std::int64_t checks =
        ((RETAIN_NOW_BOUND_NS - RETAIN_WRITE_BUDGET_NS) / period) - 1;
    return checks > 1 ? checks : 1;
}

// Writes retain files on a thread of its own, so that a slow fsync never
// holds up the liveness loop of scada-tagd (decision D-45). Of several
// files of one owner waiting, only the newest is written.
class RetainWriter {
public:
    struct Done {
        std::string owner;
        std::uint64_t token = 0;  // as submitted
        bool written = false;
        std::string detail;  // why not
        std::size_t values = 0;
        bool final = false;
        GenerationIdentity source;
        // A removal of retain files instead of a write: the files removed;
        // `written` false if the directory could not be synced.
        bool removal = false;
        std::vector<std::string> removed;
        // The written_time_ns of the file written.
        std::int64_t written_time_ns = 0;
        // From the submit of the file to the end of its write, by the clock
        // of RetainFileOps (decision D-62).
        std::int64_t took_ns = 0;
        // The alive file instead of a retain file (decision D-171).
        bool alive = false;
    };

    // `dir_fd` and `ops` are borrowed and stay valid while this object
    // lives.
    explicit RetainWriter(int dir_fd,
                          RetainFileOps& ops = system_retain_file_ops());
    // Stops the thread after the file it is writing, if any; files still
    // waiting are not written.
    ~RetainWriter();
    RetainWriter(const RetainWriter&) = delete;
    RetainWriter& operator=(const RetainWriter&) = delete;
    RetainWriter(RetainWriter&&) = delete;
    RetainWriter& operator=(RetainWriter&&) = delete;

    // Queues `file` for `owner`, replacing a file of `owner` still waiting.
    void submit(const std::string& owner, RetainFile file, std::uint64_t token);
    // Queues `file` as the alive file, replacing one still waiting. It is
    // written only when no retain file waits (decision D-171): a retain
    // file never waits behind it for more than the one being written.
    void submit_alive(AliveFile file);
    // Queues the removal of the files `names` of the retain directory, then
    // an fsync of the directory.
    void submit_removal(std::vector<std::string> names);
    // What was written or failed since the previous call.
    [[nodiscard]] std::vector<Done> take_done();
    // Results that could not be recorded (a failed allocation), since the
    // start.
    [[nodiscard]] std::uint64_t lost() const;
    // The owner whose file is being written now; empty if none.
    [[nodiscard]] std::string in_flight() const;
    // Waits, at most `limit`, until nothing waits and nothing is being
    // written. False if the limit was reached.
    [[nodiscard]] bool wait_idle(std::chrono::milliseconds limit);

private:
    struct Job {
        RetainFile file;
        std::uint64_t token = 0;
        std::int64_t submitted_ns = 0;  // by the clock of ops_
    };

    void run(const std::stop_token& stop);
    // Under `mutex_`: keeps `done` for take_done, or counts it lost when it
    // cannot be kept or the file calls say so (RetainFileOps::result_lost).
    void record(Done done) noexcept;
    [[nodiscard]] Done remove_files(const std::vector<std::string>& names);

    int dir_fd_;
    RetainFileOps& ops_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::map<std::string, Job, std::less<>> waiting_;  // guarded by mutex_
    std::vector<Done> done_;                           // guarded by mutex_
    std::vector<std::string> removals_;                // guarded by mutex_
    std::optional<AliveFile> alive_;                   // guarded by mutex_
    std::uint64_t lost_ = 0;                           // guarded by mutex_
    bool busy_ = false;                                // guarded by mutex_
    std::string in_flight_;                            // guarded by mutex_
    // Last: started after everything it uses, stopped and joined first.
    std::jthread thread_;
};

class RetainKeeper {
public:
    // `retain_dir` empty: no file is read or written, and the owners of a
    // retired generation count as done at once. Otherwise the directory
    // must be one scada-tagd may use (owned by `tagd_uid`, mode 2750, as
    // the base directory, and the group of the base directory `base_fd`;
    // it is not created); its stale temporary files are
    // removed. `config_hash` is that of the tag set scada-tagd runs with; it
    // goes into every file written. The codes of `open_base_directory` on
    // an error.
    // `ops`, borrowed for the life of the keeper, are the file system calls
    // of its writer.
    // The alive file found in the directory is loaded (decision D-171); one
    // that cannot be read starts an empty table and is reported at the
    // first `check`. `alive_period_ns` is the period of the alive file
    // (ALIVE_PERIOD_NS; tests use less).
    [[nodiscard]] static Result<std::unique_ptr<RetainKeeper>> open(
        const std::string& retain_dir, std::uint32_t tagd_uid, int base_fd,
        std::uint32_t interval_ms, const ConfigHash& config_hash,
        std::string& detail, RetainFileOps& ops = system_retain_file_ops(),
        std::int64_t alive_period_ns = ALIVE_PERIOD_NS);

private:
    // Only `open` can name it, so only `open` can construct.
    struct Key {
        explicit Key() = default;
    };

public:
    // For `open` alone.
    RetainKeeper(Key key, Fd directory, std::uint32_t tagd_uid,
                 std::int64_t interval_ns, const ConfigHash& config_hash,
                 RetainFileOps& ops, std::int64_t alive_period_ns);

    RetainKeeper(const RetainKeeper&) = delete;
    RetainKeeper& operator=(const RetainKeeper&) = delete;
    RetainKeeper(RetainKeeper&&) = delete;
    RetainKeeper& operator=(RetainKeeper&&) = delete;
    ~RetainKeeper();

    // Whether a retain directory is in use.
    [[nodiscard]] bool persists() const noexcept { return directory_.valid(); }

    // Finishes the generation `generation` of the base directory open as
    // `base_fd` at once, for a generation in which no process is attached:
    // the RETAIN tags of every owner are read and written FINAL, and this
    // returns once the files are on disk. Called at start, before scada-tagd
    // removes such a generation, so that what processes wrote there after
    // the last retain write is not lost.
    void finish_now(int base_fd, std::uint64_t generation,
                    std::int64_t now_mono_ns, CheckReport& report);

    // Watches the current generation, open as `dir_fd`, which must stay
    // open while this object lives. The codes of HeaderView::open.
    [[nodiscard]] Status watch_current(int dir_fd, std::uint64_t generation,
                                       std::string& detail);

    // Watches the retired generation `generation` of the base directory
    // open as `base_fd`, retired at `now_mono_ns`; call `watch_current`
    // first. Its owners are finished and it is removed by `check`. Returns
    // the state its header has, or nothing if it has no usable header; such
    // a generation is removed once no process holds a lock in it.
    // `retired_at` is the stamp a value read from its regions takes
    // (decision D-279, D2): a time no write in a newer generation can
    // precede, or the unknown stamp `RetainStamp{}` where none is known.
    std::optional<GenerationState> watch_retired(int base_fd,
                                                 std::uint64_t generation,
                                                 std::int64_t now_mono_ns,
                                                 const RetainStamp& retired_at);

    // The stamp of now, by the clocks a retain file is stamped with (D-59).
    [[nodiscard]] RetainStamp stamp_now() noexcept;

    // Records the start of scada-tagd: `stamp`, taken before the start
    // creates a generation, and `created`, the generation it created, if it
    // created one (decision D-279, D2).
    void note_start(const RetainStamp& stamp) noexcept;
    void note_created(std::uint64_t created) noexcept;

    // The stamp values read from the retired generation `generation`, found
    // at start, take (decision D-279, D2): a time no write in a newer
    // generation can precede. The stamp of the start if the next newer
    // generation in the base directory open as `base_fd` is the one this
    // start created, or if there is none yet (the one the start creates
    // comes after it). Otherwise the newer generation was created before
    // this start, at a time only its header's wall-clock time tells, which a
    // step of the clock makes unsafe: the unknown stamp `RetainStamp{}`,
    // which is provably later than nothing (the systems review of PR 373).
    [[nodiscard]] RetainStamp start_retired_stamp(int base_fd,
                                                  std::uint64_t generation);

    // Stops watching the current generation: called when a new current
    // generation could not be watched, so that the one before it, now
    // retired, is not also watched as current (#331, D-262).
    void forget_current() noexcept { current_.reset(); }

    // Loads the values on file for every owner watched (section 12), so
    // that a file is written only when a value differs from it, and marks
    // for writing an owner that has a value but no file, or whose file
    // holds a tag it has in no watched generation. Files that fail their
    // checks are reported at the next `check`.
    void load();

    // One round of section 12 and 11.3, step 3, as GenerationHost::check
    // describes it. `base_fd` is the base directory. `alive` are the
    // processes of the current generation that this check found alive
    // (contract 10.1), and `sample` the clocks taken at its start
    // (`RetainFileOps::clock_now`): each such process whose owners with
    // RETAIN tags all have a ready `tags` region, and each process alive in
    // a retired generation, is stamped in the alive file (decision D-171).
    void check(int base_fd, std::int64_t now_mono_ns, CheckReport& report,
               const RetainClockSample& sample = {},
               std::span<const std::string> alive = {});

    // True if the alive file found at start was written in the boot
    // `boot`, not all zero (decision D-171: scada-tagd ran in this boot).
    [[nodiscard]] bool alive_file_of_boot(const BootId& boot) const noexcept {
        return boot != BootId{} && alive_loaded_boot_ == boot;
    }

    // The alive table (tests).
    [[nodiscard]] const AliveTable& alive_table() const noexcept {
        return alive_;
    }

    // Reads the current generation and writes every owner whose values
    // changed, now, and waits until the files are on disk; then stamps the
    // processes the last check found alive with the clocks now and writes
    // the alive file (decision D-171: at a clean stop, after the owner
    // files).
    void flush(CheckReport& report);

    // The period of the checks, `period_ns` > 0 (a value not positive is
    // taken as 1 ns), which sets how many checks pass between two writes of
    // one owner's file (`checks_between_writes`, decision D-62). Until it
    // is called, the period is the `heartbeat_check_ms` of the tag set.
    void set_check_period(std::int64_t period_ns) noexcept {
        checks_between_writes_ = checks_between_writes(period_ns);
    }

    // The `config_hash` written into every file from now on: that of the
    // tag set of a new generation, after a change while running (decision
    // D-228). A file written for a retired generation's owner carries it
    // too, as at a start that finds such a generation.
    void set_config_hash(const ConfigHash& config_hash) noexcept {
        config_hash_ = config_hash;
    }

    // Waits until the writer has finished every file handed to it, and
    // reports what it did; hands it nothing new.
    void wait_written(CheckReport& report);

    // The retired generations still watched, in ascending order.
    [[nodiscard]] std::vector<std::uint64_t> retired() const;

    // The regions of other processes the watches could not map at their
    // latest look (contract 3.3; D-271): each `proc` region whose probe was
    // refused is appended to `procs`; the count of the `tags` regions whose
    // latest look was refused (`PeerRegions::refusals`) is returned, and
    // the latest refusal of a watch with such a region is in `latest_tags`.
    // Not real-time; it can wait behind a look of the same watch.
    std::uint64_t refusals(std::vector<RegionRefusal>& procs,
                           RegionRefusal& latest_tags);

    // Whether the retained values of `owner` reach the disk (tag database
    // 12; D-402): `failing` from a failed write of its newest file, or a
    // write whose result the writer lost, until a write of it succeeds; and
    // those writes since this keeper was opened. Nothing failed for an
    // owner never written. Without a retain directory nothing reaches a
    // disk: `failing` always, with no write counted.
    struct Health {
        bool failing = false;
        std::uint64_t write_failures = 0;
    };
    [[nodiscard]] Health health(std::string_view owner) const;

private:
    struct RetainedTag {
        std::string name;
        std::uint32_t slot = 0;
        TagType type = TagType::BOOL;
        bool now = false;  // RETAIN_NOW
    };
    struct WatchedOwner {
        std::size_t index = 0;
        std::string name;
        std::uint16_t process_index = 0;
        std::vector<RetainedTag> tags;
        // Retired generations: what it left there is on disk (or, after the
        // timeout, what could be read), or it has a region in the current
        // generation already.
        bool done = false;
        // Retired generations: the FINAL file was handed to the writer.
        bool final_submitted = false;
    };
    struct WatchedProcess {
        ProcRegionParameters region;
        std::uint32_t heartbeat_timeout_ms = 0;
        ProcProbe probe;
    };
    struct Watched {
        std::uint64_t generation = 0;
        GenerationIdentity identity;
        Fd directory;  // retired generations only; the current one is borrowed
        int dir_fd = -1;
        std::unique_ptr<HeaderView> header;
        std::unique_ptr<PeerRegions> peers;
        std::vector<WatchedOwner> owners;
        std::vector<WatchedProcess> processes;
        std::int64_t retired_mono_ns = 0;
        // Retired generations: the stamp a value read from their regions
        // takes (decision D-279, D2).
        RetainStamp retired_stamp;
        bool removal_reported = false;
        // The layout version of its header, once read as another version
        // than this build's: it never changes, so a header that cannot be
        // read later still counts as of that version (D-304).
        std::optional<std::uint32_t> foreign_layout;
        // Kept past the timeout because a `proc` region in it is locked
        // and it is of another layout version (#234, D-304), reported once.
        bool kept = false;
        // It was kept and its last lock is released: its removal is
        // reported as such.
        bool was_kept = false;
    };
    struct OwnerState {
        std::map<std::string, RetainedValue, std::less<>> values;
        bool dirty = false;
        bool urgent = false;  // a RETAIN_NOW tag changed
        // When the last file was handed to the writer.
        std::optional<std::int64_t> last_write_mono_ns;
        // Checks since then, up to checks_between_writes_ (decision D-62).
        std::int64_t checks_since_write = 0;
        // Decision D-62: the earliest time the oldest RETAIN_NOW change not
        // yet handed to the writer can have happened (the check before the
        // one that saw it).
        std::optional<std::int64_t> urgent_since_mono_ns;
        // The files handed to the writer whose result has not come, each
        // with the time it was handed over and the earliest time of the
        // RETAIN_NOW change it carries, so that each is measured on its own
        // result (review F1 of #111). A file the writer replaced before it
        // began has no result; its change is on disk with the next one.
        struct PendingWrite {
            std::uint64_t token = 0;
            std::int64_t submitted_mono_ns = 0;
            std::optional<std::int64_t> since_mono_ns;
        };
        std::vector<PendingWrite> pending_writes;
        // A late write was reported and not yet followed by one within the
        // bound.
        bool late_reported = false;
        std::int64_t next_retry_mono_ns = 0;
        // The newest retired generation this owner was seen to leave, whose
        // values the file therefore holds; sticky (decision D-45).
        std::optional<GenerationIdentity> final_source;
        // The FINAL mark of the last file on disk.
        std::optional<GenerationIdentity> final_on_disk;
        bool has_file = false;         // a valid file of it is on disk
        std::uint64_t token = 0;       // of the last file submitted
        std::uint64_t done_token = 0;  // of the last file the writer finished
        std::uint64_t write_failures = 0;  // every write that failed (D-402)
        bool failing = false;  // the last write failed and was reported
        // At the last read: the `tags` region of the owner in the current
        // generation was mapped, and it held a value restored BAD under an
        // age bound that this keeper keeps on file (decision D-171).
        bool region_ready = false;
        bool tripped = false;
        // The tags the last read found marked bad by the owner (`forget`).
        std::set<std::string, std::less<>> forgotten;
        // The values the owner has not written since they were loaded or
        // restored, with the stamp of the file they came from (decision
        // D-59); a write of the owner removes the entry.
        std::map<std::string, RetainStamp, std::less<>> not_written;
        // The values of the owner's own file that a provably later file
        // outranked at the load, with the own file's stamp (decision D-279,
        // D2): the same record read again from a retired generation is that
        // file's record, not a write of unknown age.
        std::map<std::string, std::pair<RetainedValue, RetainStamp>,
                 std::less<>>
            outranked;
        // The written_time_ns of the owner's file on disk, as last read or
        // written; nothing if it has none known (review D4 of #93).
        std::optional<std::int64_t> written_time_on_disk;
    };

    // Keeps in `state.outranked` each record of the owner's own file that
    // `loaded` took from a provably later file instead (decision D-279, D2).
    static void note_outranked(OwnerState& state,
                               const std::vector<WantedValue>& wanted,
                               const LoadedValues& loaded);
    // Fills `watched.owners` and `watched.processes` from its header.
    void describe(Watched& watched, bool retired,
                  std::int64_t now_mono_ns) const;
    // Loads the values in each owner's own file for the owners of
    // `watched`; values of other owners' files are left to the adoption
    // (decision D-269). Names of the owner's own file go to `own_names`,
    // each once however many generations hold the owner (D-279, D1).
    using OwnNames =
        std::map<std::string, std::set<std::string, std::less<>>, std::less<>>;
    void load_watched(const Watched& watched, OwnNames& own_names);
    // Whether `finish` writes nothing for `owner` from the retired
    // `watched`, which it has `left` or which `timed_out`: a newer
    // generation holds its values (D-59), or it never attached there
    // (D-269).
    [[nodiscard]] bool nothing_from(int base_fd, const Watched& watched,
                                    const WatchedOwner& owner, bool left,
                                    bool timed_out,
                                    std::int64_t now_mono_ns) const;
    // Whether `owner`'s tags region was made in `watched`, so that the
    // owner attached there at some time (decision D-269).
    [[nodiscard]] static bool region_made(const Watched& watched,
                                          const WatchedOwner& owner) noexcept;

    // Reads the RETAIN tags of `owner` in `watched` into the state of its
    // name. False if its `tags` region is missing.
    bool read_owner(const Watched& watched, const WatchedOwner& owner);
    // Drops the value of `tag` from the owner's file at its next write: the
    // owner marked it bad (decision D-45).
    static void forget(OwnerState& state, const RetainedTag& tag);
    // The stamp a file of `state` is written with: the one place that
    // decides what the age of a restored value measures (contract 1.1,
    // section 12, "What this age measures"; decision D-59, B2).
    [[nodiscard]] RetainStamp file_stamp(const OwnerState& state);
    // What `read_owner` learns from `copy`, a record of `tag` that holds a
    // value or is BAD with RESTORED (contract 1.1, section 12): a change of
    // value, quality or flags makes the owner dirty; a write of the owner,
    // unlike the restore, ends the stamp it came with. A value read from a
    // retired generation is no write in this life: it takes `read_stamp`,
    // the time that generation retired, or keeps an older stamp if the
    // keeper had it already (decision D-279, D2);
    // `read_stamp` is null for the current generation. True for a restore of
    // a value this keeper does not have as it is on file, which
    // `note_restores` takes.
    [[nodiscard]] static bool note_value(OwnerState& state,
                                         const RetainedTag& tag,
                                         const RecordCopy& copy,
                                         const RetainStamp* read_stamp);
    // Takes the restored records `copies` of `tags` of `owner` with the
    // value, quality, flags and stamp of the file they came from, marked
    // adopted when that file is another owner's (decision D-59, review B2,
    // B3); a source no longer found gives an unknown age and SOURCE_NOT_FINAL.
    void note_restores(const std::string& owner,
                       std::span<const RetainedTag> tags,
                       std::span<const RecordCopy> copies);
    void read_current();

    // Decision D-171: stamps the processes of `alive` and of the retired
    // generations, and hands the alive file to the writer when it is due.
    void keep_alive(std::int64_t now_mono_ns, const RetainClockSample& sample,
                    std::span<const std::string> alive);
    // The processes alive in a retired generation and not in `alive`,
    // stamped with `sample` once `retired_ready` (decision D-171).
    void stamp_retired(std::int64_t now_mono_ns,
                       const RetainClockSample& sample,
                       std::span<const std::string> alive);
    // At a stop whose owner files are on disk: reports an alive file still
    // being written when the stop reached RETAIN_WAIT_LIMIT.
    void note_alive_unsaved(CheckReport& report) const;
    // True if every owner with RETAIN tags of `process` in the current
    // generation has a `tags` region the last read found ready; `tripped`
    // if one of them holds a record restored BAD (decision D-171).
    bool current_ready(std::string_view process, bool& tripped) const;
    // True if every owner with RETAIN tags of `process` in the retired
    // generation `watched` has its `tags` region there; `tripped` if one
    // of them holds a record restored BAD under an age bound.
    static bool retired_ready(const Watched& watched, std::string_view process,
                              bool& tripped);
    // At a stop: the processes the last check found alive stamped with the
    // clocks now, and the alive file written (decision D-171); nothing if
    // `report` says the writer did not finish within its bound.
    void stamp_at_stop(std::int64_t now_mono_ns, CheckReport& report);
    // Hands the alive file, stamped with the clocks now, to the writer.
    void submit_alive(std::int64_t now_mono_ns);
    // What the writer did with the alive file `done`.
    void note_alive_done(const RetainWriter::Done& done, CheckReport& report);

    // True if the current generation has a ready `tags` region of the
    // owner `name` (decision D-45: then no file is written for it from an
    // older generation).
    [[nodiscard]] bool current_has_region(const std::string& name);

    // Hands the file of `name` to the writer. Out of memory it throws with
    // the owner's state unchanged, still due for writing (D-262).
    void submit(const std::string& name, std::int64_t now_mono_ns);
    // The owner's state once its file is handed over.
    static void mark_submitted(OwnerState& state,
                               std::int64_t now_mono_ns) noexcept;
    // Applies what the writer did.
    void collect(std::int64_t now_mono_ns, CheckReport& report);
    // What `collect` does when the writer lost results since the last look.
    void note_lost_results(CheckReport& report);
    // A file the writer wrote: the state of its owner, and the report.
    static void note_written(const RetainWriter::Done& done, OwnerState& state,
                             CheckReport& report);
    // Decision D-62: reports, once until a later one is within the bound, a
    // RETAIN_NOW change that took longer than RETAIN_NOW_BOUND_NS to reach
    // the disk with the file `done`, and forgets the files up to it.
    static void note_time_to_disk(const RetainWriter::Done& done,
                                  OwnerState& state, CheckReport& report);
    // Decision D-62: a file `done` that failed; the RETAIN_NOW changes it
    // carried wait for the next file.
    static void note_failed_write(const RetainWriter::Done& done,
                                  OwnerState& state);

    // True if a generation newer than `generation` in the base directory
    // `base_fd` has a ready `tags` region of `owner`, or the owner's file
    // already marks a newer generation as left (decision D-45).
    [[nodiscard]] bool newer_region_exists(int base_fd,
                                           std::uint64_t generation,
                                           const std::string& owner,
                                           std::int64_t now_mono_ns) const;

    // The processes of `watched` that still hold the lock of their `proc`
    // region, as "<process> (pid <pid>)".
    [[nodiscard]] static std::vector<std::string> still_attached(
        Watched& watched, std::int64_t now_mono_ns);
    // Makes every count of `queues` unknown.
    static void forget_counts(std::vector<UnconsumedQueue>& queues);
    // The consumer's cursor and the `write_seq` of queue `queue_id` of
    // `watched`, or nothing if either cannot be read.
    [[nodiscard]] static std::optional<std::pair<std::uint64_t, std::uint64_t>>
    queue_pair(Watched& watched, std::size_t queue_id,
               std::int64_t now_mono_ns);
    // The queues of `watched` that still hold records (decision D-54).
    [[nodiscard]] static std::vector<UnconsumedQueue> unconsumed_records(
        Watched& watched, std::int64_t now_mono_ns);
    // True if `owner` has left the retired generation `watched`.
    [[nodiscard]] static bool has_left(Watched& watched,
                                       const WatchedOwner& owner,
                                       std::int64_t now_mono_ns);
    // A retired generation, one round.
    void finish(int base_fd, Watched& watched, std::int64_t now_mono_ns);

    // Waits for the writer, at most RETAIN_WAIT_LIMIT; reports reaching it.
    void wait_bounded(CheckReport& report);
    // Removes the retired generations that are done.
    // For `watched`, past its timeout: true if it is of another layout
    // version and a `proc` region in it is locked, or its directory cannot
    // be listed, so that it is kept (#234, D-304); reported once. When its
    // last lock is released, its timeout is set to have just passed, so
    // that the bound of section 3.3 counts from then.
    bool keep_foreign(Watched& watched, std::int64_t now_mono_ns,
                      CheckReport& report) const;
    void remove_done(int base_fd, std::int64_t now_mono_ns,
                     CheckReport& report);
    // Takes into the state of every owner of the current generation that
    // has no region there the values of its RETAIN tags that only other
    // owners' files hold (a tag that moved, decision D-59); those owners are
    // then written. False if not every file could be looked at (review B5).
    [[nodiscard]] bool adopt_moved_values();
    // Removes the files of owners that are in no generation any more, once
    // `adopt_moved_values` ran and every owner of the current generation
    // with values has its file on disk; then, once per current generation,
    // `purge_lost_tags`.
    void remove_files_of_gone_owners();
    // Decision D-279: drops from each current owner's state, and so from its
    // next file, the values of tags it does not own in the current
    // generation. Called once their new owners' files are on disk, so that a
    // value is never only in a file about to lose it.
    void purge_lost_tags();
    // Decision D-279 (the single pass): what `load_retained` gives for
    // `wanted` of `owner`, served from one look at the directory for every
    // owner this keeper watches, built at the first request of the pass;
    // a request it does not cover is looked up on its own.
    [[nodiscard]] LoadedValues loaded_for(std::string_view owner,
                                          std::span<const WantedValue> wanted);
    // Builds the pass of `loaded_for`.
    void build_pass();
    // Reports each file `loaded` rejected, once per file (FILE_REJECTED).
    void report_rejected(const LoadedValues& loaded);
    // Reports each ambiguous choice of `loaded`, a look for `owner` with
    // the types of `wanted`, as AMBIGUOUS_RESTORE (decision D-279).
    void report_ambiguous(const std::string& owner,
                          std::span<const WantedValue> wanted,
                          const LoadedValues& loaded);
    // Decision D-279, migration (m2): at the first check of this keeper,
    // marks every current owner with a file to be written again.
    void rewrite_at_first_check();
    // Ends the pass: the next request looks at the directory again. A check,
    // a `load` and a `finish_now` are one pass each, so the files written
    // since are seen.
    void end_pass() noexcept { pass_.reset(); }

    Fd directory_;  // the retain directory; invalid if none
    RetainFileOps& ops_;
    // Decision D-279, D2: the start of scada-tagd, see `note_start`.
    RetainStamp start_stamp_{};
    // Only the start's creation sets it, so after a live change it still
    // names the generation the start created.
    std::optional<std::uint64_t> created_at_start_;
    // Decision D-171.
    AliveTable alive_;
    BootId alive_loaded_boot_{};  // of the alive file found at start
    bool alive_pending_ = false;  // handed to the writer, no result yet
    // The record that no retain directory was given, said once (D-402).
    bool not_kept_reported_ = false;
    bool alive_failing_ = false;  // the last write failed and was reported
    std::uint64_t alive_failures_ = 0;
    // The processes the last check stamped, for the stamp at a stop.
    // A process the last check stamped, and the retired generation it was
    // alive in (nothing: the current one).
    struct AliveSight {
        std::string process;
        std::optional<std::uint64_t> retired;
    };
    std::vector<AliveSight> alive_last_check_;
    std::uint32_t tagd_uid_ = 0;
    std::int64_t interval_ns_ = 0;
    std::int64_t checks_between_writes_ =
        checks_between_writes(RETAIN_NOW_BOUND_NS / 4);
    // The time of the previous check, nothing before the first.
    std::optional<std::int64_t> last_check_mono_ns_;
    ConfigHash config_hash_{};
    std::unique_ptr<Watched> current_;
    std::vector<std::unique_ptr<Watched>> retired_;
    std::map<std::string, OwnerState, std::less<>> states_;
    // Files reported as failing their checks, so that each is reported once.
    std::set<std::string, std::less<>> rejected_seen_;
    std::vector<RetainProblem> pending_problems_;
    bool gone_owners_removed_ = false;
    // Decision D-279, migration: the first check of this keeper writes the
    // file of every current owner again, with its stamps.
    bool first_check_done_ = false;
    // Decision D-279: one look at the directory, per owner name the union of
    // the RETAIN tags of every generation watched, and what it found.
    struct PassOwner {
        std::vector<std::string> names;   // the wanted names, owned here
        std::vector<WantedValue> wanted;  // views of `names`
        // Each wanted tag once, while the pass is built.
        std::set<std::pair<std::string_view, TagType>> seen;
        // Where each name is in `wanted`: one place per type it has.
        std::unordered_map<std::string_view, std::vector<std::size_t>> at;
        LoadedValues loaded;
    };
    struct Pass {
        std::map<std::string, PassOwner, std::less<>> owners;
        std::size_t files_read = 0;
    };
    std::optional<Pass> pass_;
    bool moved_values_adopted_ = false;
    bool adoption_reported_ = false;          // an incomplete look, logged once
    std::int64_t next_adoption_mono_ns_ = 0;  // the next look, if incomplete
    std::uint64_t writer_lost_ = 0;  // RetainWriter::lost at the last look
    // Last: destroyed first, while the directory is still open.
    std::unique_ptr<RetainWriter> writer_;
};

}  // namespace scada::tag

#endif  // SCADA_TAG_RETAIN_KEEPER_H
