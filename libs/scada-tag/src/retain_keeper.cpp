#include "retain_keeper.h"

#include "alive_file.h"
#include "header_view.h"
#include "layout.h"
#include "peer_regions.h"
#include "proc_region.h"
#include "queue_region.h"
#include "region_file.h"
#include "retain_file.h"
#include "shared_memory.h"
#include "tag_record.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/common/thread_policy.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/liveness.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <fcntl.h>

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::tag {

namespace {

// A retained value as text for a log record (decision D-279): a BOOL as
// 0 or 1, an INT64 signed, a FLOAT64 in the shortest form that reads back
// the same bits.
std::string value_text(TagType type, std::uint64_t bits) {
    switch (type) {
        case TagType::INT64:
            return std::to_string(std::bit_cast<std::int64_t>(bits));
        case TagType::FLOAT64: {
            // The longest text of a double: 24 bytes.
            constexpr std::size_t DOUBLE_TEXT_BYTES = 32;
            std::array<char, DOUBLE_TEXT_BYTES> text{};
            const std::to_chars_result written =
                std::to_chars(text.data(), text.data() + text.size(),
                              std::bit_cast<double>(bits));
            return written.ec == std::errc{}
                       ? std::string(text.data(), written.ptr)
                       : std::to_string(bits);
        }
        case TagType::BOOL:
        case TagType::UINT64:
        case TagType::STRING:
            break;
    }
    return std::to_string(bits);
}

// A file's stamp as one log value of at most 70 bytes (decision D-279):
// written_time_ns/written_boottime_ns/boot_id in hex/clock_synced.
std::string stamp_text(const RetainStamp& stamp) {
    constexpr std::string_view HEX = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4U;
    constexpr unsigned LOW = 0x0FU;
    std::string text = std::to_string(stamp.written_time_ns) + "/" +
                       std::to_string(stamp.written_boottime_ns) + "/";
    for (const std::uint8_t byte : stamp.boot_id) {
        text.push_back(HEX[byte >> NIBBLE]);
        text.push_back(HEX[byte & LOW]);
    }
    text += stamp.clock_synced ? "/1" : "/0";
    return text;
}

constexpr std::int64_t NS_PER_MS = 1'000'000;
// The names of owners with unsaved values that `values unsaved at exit`
// lists, in bytes: below the 96 of a log value, with room for ", ...".
constexpr std::size_t UNSAVED_NAMES_BYTES = 88;
constexpr std::int64_t RETIRED_TIMEOUT_NS =
    std::int64_t{RETIRED_GENERATION_TIMEOUT_MS} * NS_PER_MS;

// True if `copy`, a record of a tag of type `type`, holds a value worth
// keeping (decision D-45): a value an owner may store, of quality GOOD or
// UNCERTAIN, not NOT_INIT.
bool holds_value(const RecordCopy& copy, TagType type) noexcept {
    const bool quality = copy.quality == to_raw(Quality::GOOD) ||
                         copy.quality == to_raw(Quality::UNCERTAIN);
    return quality &&
           (copy.quality_flags & to_raw(QualityFlag::NOT_INIT)) == 0 &&
           (type != TagType::BOOL || copy.value <= 1);
}

// True if `copy` was written by a restore: RESTORED is set.
bool is_restore(const RecordCopy& copy) noexcept {
    return (copy.quality_flags & to_raw(QualityFlag::RESTORED)) != 0;
}

// True if `copy` has quality BAD and was written (NOT_INIT not set).
bool written_bad(const RecordCopy& copy) noexcept {
    return copy.quality == to_raw(Quality::BAD) &&
           (copy.quality_flags & to_raw(QualityFlag::NOT_INIT)) == 0;
}

// True if `copy` may be what a restore under an age bound wrote (contract
// 1.1, section 12): BAD with RESTORED and a value of the tag's type. It is
// judged against the files, not taken as the owner marking the value bad.
bool bound_restore(const RecordCopy& copy, TagType type) noexcept {
    return written_bad(copy) &&
           (copy.quality_flags & to_raw(QualityFlag::RESTORED)) != 0 &&
           (type != TagType::BOOL || copy.value <= 1);
}

// True if `copy` says its owner marked the value bad: quality BAD, written
// by the owner (NOT_INIT not set), and no restore under an age bound. Its
// record is removed from the file (decision D-45). A NOT_INIT record says
// nothing about the value on file.
bool disowned(const RecordCopy& copy, TagType type) noexcept {
    return written_bad(copy) && !bound_restore(copy, type);
}

// The value an owner stored in `copy`, a record of a tag `name` of type
// `type` that holds a value (decision D-59): quality and flags are kept.
// NOT_INIT is not set in such a record, OWNER_DOWN is never stored and
// RESTORED is the mark of a restore, not of the value.
RetainedValue value_seen(const std::string& name, TagType type,
                         const RecordCopy& copy) {
    return {
        name, type, copy.value, copy.source_time_ns,
        copy.quality == to_raw(Quality::GOOD) ? Quality::GOOD
                                              : Quality::UNCERTAIN,
        // Review B4: STALE and COMM_FAIL describe the live link and are
        // not restored; kept, a flapping link would rewrite the file at
        // every interval.
        static_cast<std::uint16_t>(copy.quality_flags & RETAIN_CARRIED_FLAGS)};
}

// True if `copy` is exactly what the restore of `on_file` wrote, and the
// owner has not written the tag since: UNCERTAIN, or BAD under an age bound
// (contract 1.1, section 12), RESTORED with the carried flags of the file,
// the value and source time on file. The file keeps the value and the
// quality the owner stored, which the restored record no longer shows
// (decision D-59). An owner may store RESTORED itself; a record that differs
// in quality or flags is its write, not the restore, and is kept.
bool restored_as_on_file(const RetainedValue& on_file,
                         const RecordCopy& copy) noexcept {
    const auto restored_flags = static_cast<std::uint16_t>(
        to_raw(QualityFlag::RESTORED) |
        (on_file.quality_flags & RETAIN_CARRIED_FLAGS));
    return (copy.quality == to_raw(Quality::UNCERTAIN) ||
            copy.quality == to_raw(Quality::BAD)) &&
           copy.quality_flags == restored_flags &&
           copy.type == to_raw(on_file.type) && on_file.value == copy.value &&
           on_file.source_time_ns == copy.source_time_ns;
}

// A stamp that gives no age: no boot id, not synchronised.
constexpr RetainStamp UNKNOWN_AGE_STAMP{};

// The later of two identities, by generation number.
GenerationIdentity newer(const std::optional<GenerationIdentity>& kept,
                         const GenerationIdentity& seen) noexcept {
    return kept.has_value() && kept->generation >= seen.generation ? *kept
                                                                   : seen;
}

// True if a file marked FINAL for `mark` holds what its owner left in
// `generation`: that generation itself, or a later one.
bool covers(const std::optional<GenerationIdentity>& mark,
            const GenerationIdentity& generation) noexcept {
    return mark.has_value() &&
           (mark->generation > generation.generation || *mark == generation);
}

}  // namespace

RetainWriter::RetainWriter(int dir_fd, RetainFileOps& ops)
    : dir_fd_(dir_fd),
      ops_(ops),
      thread_([this](const std::stop_token& stop) { run(stop); }) {}

RetainWriter::~RetainWriter() {
    // The thread ends after the file it is writing, if any; files still
    // waiting are not written (`flush` is what writes them at a stop).
    thread_.request_stop();
}

void RetainWriter::submit(const std::string& owner, RetainFile file,
                          std::uint64_t token) {
    {
        const std::scoped_lock lock(mutex_);
        waiting_.insert_or_assign(
            owner, Job{std::move(file), token, ops_.now_mono_ns()});
    }
    changed_.notify_all();
}

void RetainWriter::submit_alive(AliveFile file) {
    {
        const std::scoped_lock lock(mutex_);
        alive_ = std::move(file);
    }
    changed_.notify_all();
}

void RetainWriter::submit_removal(std::vector<std::string> names) {
    {
        const std::scoped_lock lock(mutex_);
        removals_.insert(removals_.end(), names.begin(), names.end());
    }
    changed_.notify_all();
}

std::vector<RetainWriter::Done> RetainWriter::take_done() {
    const std::scoped_lock lock(mutex_);
    std::vector<Done> done = std::move(done_);
    done_.clear();
    return done;
}

std::string RetainWriter::in_flight() const {
    const std::scoped_lock lock(mutex_);
    return in_flight_;
}

std::uint64_t RetainWriter::lost() const {
    const std::scoped_lock lock(mutex_);
    return lost_;
}

bool RetainWriter::wait_idle(std::chrono::milliseconds limit) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this] {
        return waiting_.empty() && removals_.empty() && !alive_.has_value() &&
               !busy_;
    });
}

RetainWriter::Done RetainWriter::remove_files(
    const std::vector<std::string>& names) {
    Done done;
    done.removal = true;
    for (const std::string& name : names) {
        if (ops_.unlink(dir_fd_, name) == 0) {
            done.removed.push_back(name);
        }
    }
    // The removals are on disk only once the directory is.
    done.written = done.removed.empty() || ops_.sync_directory(dir_fd_) == 0;
    if (!done.written) {
        done.detail = "cannot flush the retain directory";
    }
    return done;
}

void RetainWriter::run(const std::stop_token& stop) {
    // The normal scheduler, whatever its creator's: std::jthread takes no
    // attributes, so this is the thread's first statement (D-349). A
    // refusal (SCHED_IDLE that may not be left) keeps the creator's.
    (void)use_normal_scheduler();
    std::unique_lock lock(mutex_);
    for (;;) {
        const bool ready = changed_.wait(lock, stop, [this] {
            return !waiting_.empty() || !removals_.empty() ||
                   alive_.has_value();
        });
        if (!ready || stop.stop_requested()) {
            return;
        }
        const std::vector<std::string> removals = std::move(removals_);
        removals_.clear();
        std::optional<decltype(waiting_)::node_type> job;
        // Decision D-171: the alive file only when no retain file waits.
        std::optional<AliveFile> alive;
        if (removals.empty() && !waiting_.empty()) {
            job = waiting_.extract(waiting_.begin());
        } else if (removals.empty()) {
            alive = std::move(alive_);
            alive_.reset();
        }
        busy_ = true;
        try {
            in_flight_.clear();
            if (job.has_value()) {
                in_flight_ = job->key();
            } else if (alive.has_value()) {
                in_flight_ = ALIVE_FILE_NAME;
            }
        } catch (const std::exception&) {
            in_flight_.clear();  // only for the log of a stop
        }
        lock.unlock();

        Done done;
        try {
            if (job.has_value()) {
                done.owner = std::move(job->key());
                done.token = job->mapped().token;
                done.values = job->mapped().file.values.size();
                done.final = job->mapped().file.final;
                done.source = job->mapped().file.source;
                done.written_time_ns = job->mapped().file.written_time_ns;
                done.written =
                    write_retain_file(dir_fd_, done.owner, job->mapped().file,
                                      done.detail, ops_)
                        .ok();
                done.took_ns = ops_.now_mono_ns() - job->mapped().submitted_ns;
            } else if (alive.has_value()) {
                done.alive = true;
                done.written_time_ns = alive->written.written_time_ns;
                const std::int64_t started = ops_.now_mono_ns();
                done.written =
                    write_alive_file(dir_fd_, *alive, done.detail, ops_).ok();
                done.took_ns = ops_.now_mono_ns() - started;
            } else {
                done = remove_files(removals);
            }
        } catch (const std::exception& error) {
            // Nothing may leave the thread; a failed allocation is a failed
            // write, tried again later.
            done.written = false;
            done.detail = error.what();
        }

        lock.lock();
        busy_ = false;
        in_flight_.clear();
        record(std::move(done));
        changed_.notify_all();
    }
}

void RetainWriter::record(Done done) noexcept {
    try {
        if (!done.alive && !done.removal && ops_.result_lost(done.owner)) {
            ++lost_;
        } else {
            done_.push_back(std::move(done));
        }
    } catch (const std::exception&) {
        // The result is lost; the keeper treats every file it waits for as
        // failed and writes it again.
        ++lost_;
    }
}

RetainKeeper::RetainKeeper(Key /*key*/, Fd directory, std::uint32_t tagd_uid,
                           std::int64_t interval_ns,
                           const ConfigHash& config_hash, RetainFileOps& ops,
                           std::int64_t alive_period_ns)
    : directory_(std::move(directory)),
      ops_(ops),
      alive_(alive_period_ns),
      tagd_uid_(tagd_uid),
      interval_ns_(interval_ns),
      config_hash_(config_hash) {
    if (directory_.valid()) {
        writer_ = std::make_unique<RetainWriter>(directory_.get(), ops);
        // Decision D-171: the stamps of the previous run are carried until
        // their processes are seen alive. A file that cannot be read starts
        // an empty table; the processes then fall back to the age of their
        // retain files.
        std::string detail;
        const Result<AliveFile> found =
            read_alive_file(directory_.get(), tagd_uid_, detail);
        if (found.ok()) {
            alive_.load(found.value());
            alive_loaded_boot_ = found.value().written.boot_id;
        } else if (found.status().code() != StatusCode::NOT_FOUND) {
            pending_problems_.push_back({std::string(ALIVE_FILE_NAME),
                                         "ignored: " + detail,
                                         RetainProblemKind::FILE_REJECTED,
                                         {},
                                         {}});
        }
    }
}

RetainKeeper::~RetainKeeper() = default;

Result<std::unique_ptr<RetainKeeper>> RetainKeeper::open(
    const std::string& retain_dir, std::uint32_t tagd_uid, int base_fd,
    std::uint32_t interval_ms, const ConfigHash& config_hash,
    std::string& detail, RetainFileOps& ops, std::int64_t alive_period_ns) {
    Fd directory;
    if (!retain_dir.empty()) {
        Result<Fd> opened =
            open_retain_directory(retain_dir, tagd_uid, base_fd, detail);
        if (!opened.ok()) {
            return opened.status();
        }
        directory = std::move(opened).value();
        static_cast<void>(remove_retain_temporaries(directory.get()));
    }
    return std::make_unique<RetainKeeper>(Key{}, std::move(directory), tagd_uid,
                                          std::int64_t{interval_ms} * NS_PER_MS,
                                          config_hash, ops, alive_period_ns);
}

void RetainKeeper::describe(Watched& watched, bool retired,
                            std::int64_t now_mono_ns) const {
    const HeaderView& header = *watched.header;
    const HeaderContents& contents = header.contents();
    for (std::size_t i = 0; i < contents.owners.size(); ++i) {
        const OwnerInfo& info = contents.owners[i];
        WatchedOwner owner;
        owner.index = i;
        owner.name = info.name;
        owner.process_index = info.process_index;
        for (std::uint32_t slot = 0; slot < info.tag_count; ++slot) {
            const std::optional<TagEntry> entry = header.slot_entry(i, slot);
            if (!entry.has_value() || entry->type == TagType::STRING) {
                continue;
            }
            bool retain = (entry->flags & to_raw(TagFlag::RETAIN)) != 0;
            bool now = (entry->flags & to_raw(TagFlag::RETAIN_NOW)) != 0;
            // In a retired generation, a tag the current generation retains
            // counts too: an owner it moved to waits for this file
            // (decision D-45).
            if (retired && !retain && current_ != nullptr) {
                const std::optional<TagEntry> later =
                    current_->header->find_tag(entry->name);
                retain = later.has_value() &&
                         (later->flags & to_raw(TagFlag::RETAIN)) != 0;
                now = false;
            }
            if (retain) {
                owner.tags.push_back(
                    {std::string(entry->name), slot, entry->type, now});
            }
        }
        if (owner.tags.empty()) {
            continue;
        }
        owner.done = !persists();
        watched.peers->want(watched.dir_fd, watched.peers->tags_slot(i),
                            now_mono_ns);
        watched.owners.push_back(std::move(owner));
    }
    if (!retired) {
        return;
    }
    for (std::size_t i = 0; i < contents.processes.size(); ++i) {
        const ProcessInfo& process = contents.processes[i];
        WatchedProcess watched_process;
        watched_process.region.process = process.name;
        // Below MAX_PROCESSES, which fits 16 bits.
        watched_process.region.process_index = static_cast<std::uint16_t>(i);
        watched_process.region.generation = contents.generation;
        watched_process.region.queue_count = contents.queues.size();
        watched_process.region.uid = process.uid;
        watched_process.heartbeat_timeout_ms = process.heartbeat_timeout_ms;
        watched.processes.push_back(std::move(watched_process));
    }
}

Status RetainKeeper::watch_current(int dir_fd, std::uint64_t generation,
                                   std::string& detail) {
    Result<HeaderView> header =
        HeaderView::open(dir_fd, generation, tagd_uid_, detail);
    if (!header.ok()) {
        return header.status();
    }
    auto watched = std::make_unique<Watched>();
    watched->generation = generation;
    watched->dir_fd = dir_fd;
    watched->header = std::make_unique<HeaderView>(std::move(header).value());
    watched->identity = {generation,
                         watched->header->contents().created_time_ns};
    watched->peers = std::make_unique<PeerRegions>(watched->header->contents());
    // Decision D-269 (#344): the look for moved values and the removal of
    // gone owners' files are once per current generation, not per keeper.
    // After a change while running (D-228) the new generation's owners
    // differ; a look made for the old one would let the removal run
    // without the adoption it must follow (D-59).
    if (current_ == nullptr || current_->generation != generation) {
        moved_values_adopted_ = false;
        gone_owners_removed_ = false;
        adoption_reported_ = false;
        next_adoption_mono_ns_ = 0;
    }
    current_ = std::move(watched);
    describe(*current_, false, monotonic_ns());
    return {};
}

RetainStamp RetainKeeper::stamp_now() noexcept {
    const RetainClockSample clock = ops_.clock_now();
    return {.written_time_ns = clock.realtime_ns,
            .written_boottime_ns = clock.boottime_ns,
            .boot_id = clock.boot_id,
            .clock_synced = clock.clock_synced};
}

void RetainKeeper::note_start(const RetainStamp& stamp) noexcept {
    start_stamp_ = stamp;
}

void RetainKeeper::note_created(std::uint64_t created) noexcept {
    created_at_start_ = created;
}

RetainStamp RetainKeeper::start_retired_stamp(int base_fd,
                                              std::uint64_t generation) {
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(base_fd, ignored);
    if (!entries.ok()) {
        return {};
    }
    std::optional<std::uint64_t> successor;
    for (const std::string& entry : entries.value()) {
        const std::uint64_t newer =
            parse_generation_dir_name(entry).value_or(0);
        if (newer > generation &&
            newer <
                successor.value_or(std::numeric_limits<std::uint64_t>::max())) {
            successor = newer;
        }
    }
    if (!successor.has_value() || successor == created_at_start_) {
        return start_stamp_;
    }
    return {};
}

std::optional<GenerationState> RetainKeeper::watch_retired(
    int base_fd, std::uint64_t generation, std::int64_t now_mono_ns,
    const RetainStamp& retired_at) {
    auto watched = std::make_unique<Watched>();
    watched->generation = generation;
    watched->retired_mono_ns = now_mono_ns;
    watched->retired_stamp = retired_at;
    watched->directory =
        open_at(base_fd, generation_dir_name(generation),
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    watched->dir_fd = watched->directory.get();
    std::optional<GenerationState> state;
    if (watched->directory.valid()) {
        std::string ignored;
        Result<HeaderView> header =
            HeaderView::open(watched->dir_fd, generation, tagd_uid_, ignored);
        if (header.ok()) {
            state = header.value().state();
            watched->header =
                std::make_unique<HeaderView>(std::move(header).value());
            watched->identity = {generation,
                                 watched->header->contents().created_time_ns};
            watched->peers =
                std::make_unique<PeerRegions>(watched->header->contents());
            describe(*watched, true, now_mono_ns);
        }
    }
    retired_.push_back(std::move(watched));
    return state;
}

void RetainKeeper::note_outranked(OwnerState& state,
                                  const std::vector<WantedValue>& wanted,
                                  const LoadedValues& loaded) {
    if (!loaded.own.has_value()) {
        return;
    }
    for (std::size_t i = 0; i < wanted.size() && i < loaded.values.size();
         ++i) {
        if (!loaded.values[i].has_value() || loaded.sources.at(i).own) {
            continue;
        }
        const RetainedValue* const own =
            find_retained(*loaded.own, wanted[i].name);
        if (own != nullptr && own->type == wanted[i].type) {
            state.outranked.insert_or_assign(
                own->name, std::pair{*own, stamp_of(*loaded.own)});
        }
    }
}

void RetainKeeper::load_watched(const Watched& watched, OwnNames& own_names) {
    for (const WatchedOwner& owner : watched.owners) {
        std::vector<WantedValue> wanted;
        wanted.reserve(owner.tags.size());
        for (const RetainedTag& tag : owner.tags) {
            wanted.push_back({tag.name, tag.type});
        }
        const LoadedValues loaded = loaded_for(owner.name, wanted);
        OwnerState& state = states_[owner.name];
        for (std::size_t i = 0; i < loaded.values.size(); ++i) {
            const std::optional<RetainedValue>& value = loaded.values[i];
            if (value.has_value() && loaded.sources.at(i).own &&
                state.values.try_emplace(value->name, *value).second) {
                // Not written by the owner in this life of scada-tagd: the
                // file keeps the stamp it came with (decision D-59).
                state.not_written.insert_or_assign(value->name,
                                                   loaded.sources.at(i).stamp);
            }
        }
        note_outranked(state, wanted, loaded);
        if (loaded.own.has_value()) {
            state.has_file = true;
            state.written_time_on_disk = loaded.own->written_time_ns;
            if (loaded.own->final) {
                state.final_source =
                    newer(state.final_source, loaded.own->source);
                state.final_on_disk =
                    newer(state.final_on_disk, loaded.own->source);
            }
            // A set: an owner in the current and a retired generation loads
            // the same file twice, and its names count once (D-279, D1).
            std::set<std::string, std::less<>>& names = own_names[owner.name];
            for (const RetainedValue& value : loaded.own->values) {
                names.insert(value.name);
            }
        }
        report_rejected(loaded);
    }
}

void RetainKeeper::load() {
    if (!persists()) {
        return;
    }
    end_pass();  // a pass of its own, seeing every file as it is now
    OwnNames own_names;
    // Decisions D-59 and D-269: the own files only, for the current and
    // the retired generations alike. A value of a tag that moved is in a
    // file of its former owner, which a retired generation may still replace
    // with a FINAL one; it is taken once no generation is retired
    // (`adopt_moved_values`), or by the owner's restore at attach.
    if (current_ != nullptr) {
        load_watched(*current_, own_names);
    }
    for (const std::unique_ptr<Watched>& watched : retired_) {
        load_watched(*watched, own_names);
    }
    for (auto& [name, state] : states_) {
        // A value found only in another owner's file, or a name the owner
        // has nowhere any more: write the file anew.
        const auto names = own_names.find(name);
        const std::size_t on_file =
            names == own_names.end() ? 0 : names->second.size();
        const bool stale =
            names != own_names.end() &&
            std::ranges::any_of(names->second, [&](const std::string& tag) {
                return !state.values.contains(tag);
            });
        if (stale || state.values.size() != on_file) {
            state.dirty = true;
        }
    }
    end_pass();
}

bool RetainKeeper::read_owner(const Watched& watched,
                              const WatchedOwner& owner) {
    if (owner.tags.empty() || watched.peers == nullptr) {
        return true;
    }
    const std::span<std::byte> tags =
        watched.peers->bytes(watched.peers->tags_slot(owner.index));
    const bool current = &watched == current_.get();
    if (tags.empty()) {
        if (current) {
            states_[owner.name].region_ready = false;
        }
        return false;
    }
    OwnerState& state = states_[owner.name];
    state.forgotten.clear();
    // Decision D-279, D2: a value in the region of a retired generation is
    // not a write of the owner in this life of the keeper. It takes the
    // stamp of the generation's retirement, which no write in a newer
    // generation can precede: a rewrite never makes it look later than it
    // is, nor later than what the tag's new owner wrote since (section 12;
    // the C++ review of PR 373).
    const RetainStamp* const read_stamp =
        current ? nullptr : &watched.retired_stamp;
    // Restored values this keeper does not have as they are on file.
    std::vector<RetainedTag> restored_tags;
    std::vector<RecordCopy> restored_copies;
    // Decision D-171: the tags whose record is BAD with RESTORED.
    std::vector<std::string_view> restored_bad;
    for (const RetainedTag& tag : owner.tags) {
        const std::size_t offset =
            sizeof(RegionHeader) + (std::size_t{tag.slot} * sizeof(TagRecord));
        // The mapping has the size of the owner's tag count (PeerRegions
        // checks it), and every slot is below it.
        if (!fits(tags.size(), offset, sizeof(TagRecord))) {
            continue;
        }
        // The raw record, without the overlay of section 6.2: the value an
        // owner that has left wrote last is what is kept.
        RecordCopy copy;
        if (!read_record(shared_at<TagRecord>(tags, offset), copy) ||
            copy.type != to_raw(tag.type)) {
            continue;  // nothing learned: the record on file stays
        }
        if (disowned(copy, tag.type)) {
            // BAD without NOT_INIT, read consistently: the owner wrote the
            // tag and marked it bad, so the tag starts again BAD with
            // NOT_INIT (decision D-45, reference 14.4).
            forget(state, tag);
            continue;
        }
        if (bound_restore(copy, tag.type)) {
            restored_bad.push_back(tag.name);
        }
        if (!holds_value(copy, tag.type) && !bound_restore(copy, tag.type)) {
            // NOT_INIT: the owner has not written the tag in this life, for
            // example because its restore failed; nothing learned, the
            // record on file stays. So does anything else that is no value.
            continue;
        }
        if (note_value(state, tag, copy, read_stamp)) {
            restored_tags.push_back(tag);
            restored_copies.push_back(copy);
        }
    }
    if (!restored_tags.empty()) {
        note_restores(owner.name, restored_tags, restored_copies);
    }
    if (current) {
        // Decision D-171: every record restored BAD that this read did not
        // find marked bad by its owner, also one this keeper could not place
        // yet (a look that could not read every file).
        state.region_ready = true;
        state.tripped =
            std::ranges::any_of(restored_bad, [&state](std::string_view name) {
                return !state.forgotten.contains(name);
            });
    }
    return true;
}

void RetainKeeper::forget(OwnerState& state, const RetainedTag& tag) {
    state.forgotten.insert(tag.name);
    if (state.values.erase(tag.name) != 0) {
        state.dirty = true;
        state.urgent = state.urgent || tag.now;
    }
    state.not_written.erase(tag.name);
}

bool RetainKeeper::note_value(OwnerState& state, const RetainedTag& tag,
                              const RecordCopy& copy,
                              const RetainStamp* read_stamp) {
    const RetainedValue seen = value_seen(tag.name, tag.type, copy);
    const auto known = state.values.find(tag.name);
    if (known != state.values.end() &&
        restored_as_on_file(known->second, copy)) {
        return false;  // restored, not written since: its stamp stays
    }
    const bool same_value = known != state.values.end() &&
                            known->second.value == copy.value &&
                            known->second.source_time_ns == copy.source_time_ns;
    if (is_restore(copy) && !same_value) {
        return true;  // a restore of a value this keeper did not have
    }
    // Anything else is the owner's write, also one that kept RESTORED on a
    // value it had restored (review B1).
    if (copy.quality == to_raw(Quality::BAD)) {
        // BAD with RESTORED but not as the restore wrote it: the owner
        // marked the value bad (decision D-45).
        forget(state, tag);
        return false;
    }
    const bool unchanged = known != state.values.end() && known->second == seen;
    if (read_stamp != nullptr && known == state.values.end()) {
        // Decision D-279, D2: the record of the owner's own file, which a
        // later file outranked, keeps that file's stamp.
        const auto outranked = state.outranked.find(tag.name);
        if (outranked != state.outranked.end() &&
            outranked->second.first == seen) {
            read_stamp = &outranked->second.second;
        }
    }
    if (read_stamp == nullptr) {
        state.not_written.erase(tag.name);  // a write of the owner
    } else if (unchanged) {
        // Read from a retired generation: an older stamp stays (D2).
        state.not_written.try_emplace(tag.name, *read_stamp);
    } else {
        // Written there after the keeper last knew it: at most this old.
        state.not_written.insert_or_assign(tag.name, *read_stamp);
    }
    if (unchanged) {
        return false;
    }
    state.values.insert_or_assign(tag.name, seen);
    state.dirty = true;
    state.urgent = state.urgent || tag.now;
    return false;
}

void RetainKeeper::note_restores(const std::string& owner,
                                 std::span<const RetainedTag> tags,
                                 std::span<const RecordCopy> copies) {
    // The files the restore read, looked at again: where each value came
    // from is what decides its origin, age and FINAL mark (review B2, B3).
    std::vector<WantedValue> wanted;
    wanted.reserve(tags.size());
    for (const RetainedTag& tag : tags) {
        wanted.push_back({tag.name, tag.type});
    }
    const LoadedValues loaded =
        persists() ? loaded_for(owner, wanted) : LoadedValues{};
    OwnerState& state = states_[owner];
    for (std::size_t i = 0; i < tags.size(); ++i) {
        const RetainedTag& tag = tags[i];
        const RecordCopy& copy = copies[i];
        const std::optional<RetainedValue> on_file =
            i < loaded.values.size() ? loaded.values[i] : std::nullopt;
        RetainedValue value = value_seen(tag.name, tag.type, copy);
        RetainStamp stamp = UNKNOWN_AGE_STAMP;
        if (on_file.has_value() && on_file->value == copy.value &&
            on_file->source_time_ns == copy.source_time_ns) {
            const RetainSource& source = loaded.sources.at(i);
            value = *on_file;
            value.adopted = value.adopted || !source.own;
            value.source_not_final =
                value.source_not_final || (!source.own && !source.final);
            stamp = source.stamp;
        } else if (copy.quality == to_raw(Quality::BAD)) {
            // BAD with RESTORED that no file holds: not a restore this keeper
            // can keep, so it is a value marked bad (contract 1.1, section
            // 12; decision D-45). Only once every file could be looked at:
            // after a look that could not read a file or found one damaged
            // (contract 1.1, section 12), the file keeps the value, and the
            // record, still unknown to this keeper, is looked up again at
            // the next check.
            if (loaded.complete && loaded.rejected.empty()) {
                forget(state, tag);
            }
            continue;
        } else {
            // No file holds the restored value: it came from a file that
            // changed since, or from the owner itself (scada-link passing on
            // a slave's restored value, reference 17). Marked ADOPTED and not
            // FINAL, of unknown age: the safe side, which a restart reports
            // as a degraded restore (#90) until the owner writes the tag.
            value.adopted = true;
            value.source_not_final = true;
        }
        state.not_written.insert_or_assign(tag.name, stamp);
        const auto known = state.values.find(tag.name);
        if (known == state.values.end() || !(known->second == value)) {
            state.values.insert_or_assign(tag.name, value);
            state.dirty = true;
            state.urgent = state.urgent || tag.now;
        }
    }
}

void RetainKeeper::read_current() {
    for (const WatchedOwner& owner : current_->owners) {
        // Every check, not once a second: a region that has just appeared
        // is read at once, and so is one that was replaced.
        static_cast<void>(current_->peers->look_now(
            current_->dir_fd, current_->peers->tags_slot(owner.index)));
        static_cast<void>(read_owner(*current_, owner));
    }
}

bool RetainKeeper::region_made(const Watched& watched,
                               const WatchedOwner& owner) noexcept {
    // A tags region, once made, stays until the generation is removed: the
    // sweep removes only entries of a wrong owner, in the current
    // generation, and an owner replaces a stale region of its own name only
    // when it attaches to the current one (decision D-269).
    struct stat info {};
    return ::fstatat(watched.dir_fd, tags_region_name(owner.name).c_str(),
                     &info, AT_SYMLINK_NOFOLLOW) == 0;
}

bool RetainKeeper::current_has_region(const std::string& name) {
    if (current_ == nullptr) {
        return false;
    }
    const auto owner =
        std::ranges::find(current_->owners, name, &WatchedOwner::name);
    if (owner == current_->owners.end()) {
        return false;
    }
    const std::size_t slot = current_->peers->tags_slot(owner->index);
    static_cast<void>(current_->peers->look_now(current_->dir_fd, slot));
    return !current_->peers->bytes(slot).empty();
}

void RetainKeeper::submit(const std::string& name, std::int64_t now_mono_ns) {
    OwnerState& state = states_[name];
    if (!persists()) {
        mark_submitted(state, now_mono_ns);
        state.done_token = ++state.token;
        return;
    }
    // Everything that allocates comes first, the owner's state is changed
    // only once the writer has the file: out of memory, the owner stays
    // dirty and a later check writes it (#331, D-262).
    RetainFile file;
    file.final = state.final_source.has_value();
    if (file.final) {
        file.source = *state.final_source;
    } else if (current_ != nullptr) {
        file.source = current_->identity;
    }
    const RetainStamp stamp = file_stamp(state);
    file.written_time_ns = stamp.written_time_ns;
    file.written_boottime_ns = stamp.written_boottime_ns;
    file.boot_id = stamp.boot_id;
    file.clock_synced = stamp.clock_synced;
    file.config_hash = config_hash_;
    file.values.reserve(state.values.size());
    for (const auto& [tag, value] : state.values) {
        file.values.push_back(value);
    }
    state.pending_writes.reserve(state.pending_writes.size() + 1);
    const std::uint64_t token = state.token + 1;
    writer_->submit(name, std::move(file), token);
    const std::optional<std::int64_t> since = state.urgent_since_mono_ns;
    mark_submitted(state, now_mono_ns);
    state.token = token;
    state.pending_writes.push_back({token, now_mono_ns, since});
}

void RetainKeeper::mark_submitted(OwnerState& state,
                                  std::int64_t now_mono_ns) noexcept {
    state.dirty = false;
    state.urgent = false;
    state.last_write_mono_ns = now_mono_ns;
    state.checks_since_write = 0;
    state.urgent_since_mono_ns.reset();
}

RetainStamp RetainKeeper::file_stamp(const OwnerState& state) {
    // Decision D-59: what a later attach needs to tell the age of the
    // values, in this boot and in another. A value the owner has not written
    // since it was loaded is as old as the file it came from: while any is
    // left, the file keeps the oldest of their stamps, so that a rewrite
    // never makes an old value look new. Otherwise the time of this write.
    std::vector<RetainStamp> kept;
    for (const auto& [tag, stamp] : state.not_written) {
        if (state.values.contains(tag)) {
            kept.push_back(stamp);
        }
    }
    if (!kept.empty()) {
        return oldest_stamp(kept);
    }
    const RetainClockSample clock = ops_.clock_now();
    return {.written_time_ns = clock.realtime_ns,
            .written_boottime_ns = clock.boottime_ns,
            .boot_id = clock.boot_id,
            .clock_synced = clock.clock_synced};
}

void RetainKeeper::note_time_to_disk(const RetainWriter::Done& done,
                                     OwnerState& state, CheckReport& report) {
    std::optional<std::int64_t> submitted;
    std::optional<std::int64_t> since;
    for (const OwnerState::PendingWrite& pending : state.pending_writes) {
        if (pending.token == done.token) {
            submitted = pending.submitted_mono_ns;
        }
        // Files up to this one: a file the writer replaced carried a change
        // that is on disk only now.
        if (pending.token <= done.token && pending.since_mono_ns.has_value()) {
            since = std::min(since.value_or(*pending.since_mono_ns),
                             *pending.since_mono_ns);
        }
    }
    std::erase_if(state.pending_writes,
                  [&done](const OwnerState::PendingWrite& pending) {
                      return pending.token <= done.token;
                  });
    if (!submitted.has_value() || !since.has_value()) {
        return;
    }
    // From the earliest time of the change to the hand-over by the clock of
    // the checks, then to the disk by the clock of the writer.
    const std::int64_t took = *submitted - *since + done.took_ns;
    if (took <= RETAIN_NOW_BOUND_NS) {
        state.late_reported = false;
        return;
    }
    if (state.late_reported) {
        return;
    }
    state.late_reported = true;
    report.retain_problems.push_back(
        {done.owner,
         "a retain_now change reached the disk after " +
             std::to_string(took / NS_PER_MS) + " ms, more than " +
             std::to_string(RETAIN_NOW_BOUND_NS / NS_PER_MS) + " ms",
         RetainProblemKind::RETAIN_NOW_LATE,
         {},
         {}});
}

void RetainKeeper::note_failed_write(const RetainWriter::Done& done,
                                     OwnerState& state) {
    for (const OwnerState::PendingWrite& pending : state.pending_writes) {
        if (pending.token <= done.token && pending.since_mono_ns.has_value()) {
            state.urgent_since_mono_ns = std::min(
                state.urgent_since_mono_ns.value_or(*pending.since_mono_ns),
                *pending.since_mono_ns);
        }
    }
    std::erase_if(state.pending_writes,
                  [&done](const OwnerState::PendingWrite& pending) {
                      return pending.token <= done.token;
                  });
}

void RetainKeeper::note_written(const RetainWriter::Done& done,
                                OwnerState& state, CheckReport& report) {
    state.has_file = true;
    state.failing = false;
    state.written_time_on_disk = done.written_time_ns;
    if (done.final) {
        state.final_on_disk = newer(state.final_on_disk, done.source);
    }
    report.retain_written.push_back({done.owner, done.values, done.final});
    note_time_to_disk(done, state, report);
}

void RetainKeeper::collect(std::int64_t now_mono_ns, CheckReport& report) {
    if (!persists()) {
        // Nothing is kept, which its process must know (D-402): said once.
        if (!not_kept_reported_) {
            not_kept_reported_ = true;
            report.retain_problems.push_back(
                {"retain directory",
                 "none given: no retained value is kept",
                 RetainProblemKind::WRITE_FAILED,
                 {},
                 {}});
        }
        return;
    }
    note_lost_results(report);
    for (const RetainWriter::Done& done : writer_->take_done()) {
        if (done.alive) {
            note_alive_done(done, report);
            continue;
        }
        if (done.removal) {
            report.retain_files_removed.insert(
                report.retain_files_removed.end(), done.removed.begin(),
                done.removed.end());
            if (!done.written) {
                report.retain_problems.push_back(
                    {"retain directory",
                     done.detail,
                     RetainProblemKind::WRITE_FAILED,
                     {},
                     {}});
            }
            continue;
        }
        OwnerState& state = states_[done.owner];
        state.done_token = std::max(state.done_token, done.token);
        if (done.written) {
            note_written(done, state, report);
            continue;
        }
        note_failed_write(done, state);
        ++state.write_failures;
        // Only the newest file matters; an older one was replaced.
        if (done.token == state.token) {
            state.dirty = true;
            state.next_retry_mono_ns = now_mono_ns + RETAIN_RETRY_INTERVAL_NS;
            if (!state.failing) {
                state.failing = true;
                report.retain_problems.push_back(
                    {done.owner,
                     "cannot write: " + done.detail,
                     RetainProblemKind::WRITE_FAILED,
                     {},
                     {}});
            }
        }
    }
}

void RetainKeeper::note_lost_results(CheckReport& report) {
    const std::uint64_t lost = writer_->lost();
    if (lost == writer_lost_) {
        return;
    }
    // A result the writer could not record: every file waited for is taken
    // as failed, counted and reported as a failed write, and written again
    // (D-402: the safe side for the owner's process).
    writer_lost_ = lost;
    if (alive_pending_) {
        alive_pending_ = false;
        alive_.failed();
    }
    for (auto& [name, state] : states_) {
        if (state.done_token == state.token) {
            continue;
        }
        state.done_token = state.token;
        state.dirty = true;
        ++state.write_failures;
        if (!state.failing) {
            state.failing = true;
            report.retain_problems.push_back(
                {name,
                 "cannot write: the writer's result was lost",
                 RetainProblemKind::WRITE_FAILED,
                 {},
                 {}});
        }
    }
}

RetainKeeper::Health RetainKeeper::health(std::string_view owner) const {
    if (!persists()) {
        // No retain directory: nothing reaches a disk (D-402).
        return {.failing = true, .write_failures = 0};
    }
    const auto found = states_.find(owner);
    if (found == states_.end()) {
        return {};
    }
    return {.failing = found->second.failing,
            .write_failures = found->second.write_failures};
}

bool RetainKeeper::newer_region_exists(int base_fd, std::uint64_t generation,
                                       const std::string& owner,
                                       std::int64_t now_mono_ns) const {
    // The file already marks a newer generation as left.
    if (const auto state = states_.find(owner); state != states_.end()) {
        const std::optional<GenerationIdentity>& mark =
            state->second.final_on_disk;
        if (mark.has_value() && mark->generation > generation) {
            return true;
        }
    }
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(base_fd, ignored);
    if (!entries.ok()) {
        return false;
    }
    for (const std::string& entry : entries.value()) {
        const std::uint64_t newer =
            parse_generation_dir_name(entry).value_or(0);
        if (newer <= generation) {
            continue;
        }
        const Fd directory = open_at(
            base_fd, entry, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        Result<HeaderView> header =
            directory.valid()
                ? HeaderView::open(directory.get(), newer, tagd_uid_, ignored)
                : Result<HeaderView>(Status(StatusCode::NOT_FOUND, "gone"));
        if (!header.ok()) {
            continue;
        }
        const auto& owners = header.value().contents().owners;
        const auto found = std::ranges::find(owners, owner, &OwnerInfo::name);
        if (found == owners.end()) {
            continue;
        }
        PeerRegions peers(header.value().contents());
        const std::size_t slot =
            peers.tags_slot(static_cast<std::size_t>(found - owners.begin()));
        peers.want(directory.get(), slot, now_mono_ns);
        if (!peers.bytes(slot).empty()) {
            return true;
        }
    }
    return false;
}

std::vector<UnconsumedQueue> RetainKeeper::unconsumed_records(
    Watched& watched, std::int64_t now_mono_ns) {
    std::vector<UnconsumedQueue> found;
    if (watched.header == nullptr) {
        // Its queues cannot be told, so neither whether one held audit
        // records: one record for the generation, as for an events queue.
        found.push_back({.queue = {}, .events = true});
        return found;
    }
    const HeaderContents& contents = watched.header->contents();
    for (std::size_t queue_id = 0; queue_id < contents.queues.size();
         ++queue_id) {
        const QueueInfo& queue = contents.queues[queue_id];
        UnconsumedQueue entry{.queue = queue.name,
                              .events = queue.kind == QueueKind::EVENTS};
        const std::optional<std::pair<std::uint64_t, std::uint64_t>> pair =
            queue_pair(watched, queue_id, now_mono_ns);
        if (!pair.has_value()) {
            found.push_back(std::move(entry));  // unknown
            continue;
        }
        const auto [read, written] = *pair;
        if (read == written) {
            continue;  // empty
        }
        // A pair that is no valid one says nothing about the count.
        if (read < written && written - read <= queue.capacity) {
            entry.known = true;
            entry.first = read;
            entry.end = written;
            entry.records = written - read;
        }
        found.push_back(std::move(entry));
    }
    return found;
}

std::optional<std::pair<std::uint64_t, std::uint64_t>> RetainKeeper::queue_pair(
    Watched& watched, std::size_t queue_id, std::int64_t now_mono_ns) {
    const HeaderContents& contents = watched.header->contents();
    const QueueInfo& queue = contents.queues[queue_id];
    if (queue.producer_process >= contents.processes.size() ||
        queue.consumer_process >= watched.processes.size()) {
        return std::nullopt;
    }
    RegionIdentity identity;
    identity.kind = queue_region_kind(queue.kind);
    identity.generation = contents.generation;
    identity.size_bytes = queue_region_size(queue.capacity, queue.record_size);
    identity.owner_index = queue.producer_process;
    // Below MAX_QUEUES, which fits 16 bits.
    identity.queue_id = static_cast<std::uint16_t>(queue_id);
    identity.uid = contents.processes[queue.producer_process].uid;
    std::string ignored;
    const Result<OpenedRegion> region = open_region(
        watched.dir_fd, queue.name, identity, MapAccess::READ_ONLY, ignored);
    WatchedProcess& consumer = watched.processes[queue.consumer_process];
    if (consumer.probe.bytes().empty()) {
        // A consumer that owns no tags has not been looked at yet.
        static_cast<void>(
            consumer.probe.observe(watched.dir_fd, consumer.region,
                                   consumer.heartbeat_timeout_ms, now_mono_ns));
    }
    const std::uint64_t* const cursor =
        cursor_field(consumer.probe.bytes(), queue_id);
    if (!region.ok() || cursor == nullptr) {
        return std::nullopt;
    }
    return std::pair{load_shared(*cursor, std::memory_order_acquire),
                     queue_write_seq(region.value().memory.bytes())};
}

bool RetainKeeper::has_left(Watched& watched, const WatchedOwner& owner,
                            std::int64_t now_mono_ns) {
    // Left: the owner stored a state other than RUNNING after its last
    // write, or holds its lock no more. A stale heartbeat alone is not
    // enough: a hung owner can go on writing (decision D-45).
    if (owner.process_index >= watched.processes.size()) {
        return true;
    }
    WatchedProcess& process = watched.processes[owner.process_index];
    return !proc_lock_held(watched.dir_fd,
                           proc_region_name(process.region.process)) ||
           process.probe.observe(watched.dir_fd, process.region,
                                 process.heartbeat_timeout_ms,
                                 now_mono_ns) == DownReason::NOT_RUNNING;
}

bool RetainKeeper::nothing_from(int base_fd, const Watched& watched,
                                const WatchedOwner& owner, bool left,
                                bool timed_out,
                                std::int64_t now_mono_ns) const {
    // A newer generation holds newer values: nothing from this one. Also at
    // the timeout, while the owner hangs here (decision D-59, point 6).
    if ((left || timed_out) && newer_region_exists(base_fd, watched.generation,
                                                   owner.name, now_mono_ns)) {
        return true;
    }
    // Decision D-269: an owner that never attached in this generation held
    // nothing here; a FINAL file from it would claim this generation's
    // values and cut newer ones elsewhere.
    return left && !region_made(watched, owner);
}

void RetainKeeper::finish(int base_fd, Watched& watched,
                          std::int64_t now_mono_ns) {
    const bool timed_out =
        now_mono_ns - watched.retired_mono_ns >= RETIRED_TIMEOUT_NS;
    if (watched.peers != nullptr) {
        static_cast<void>(watched.peers->refresh(watched.dir_fd, now_mono_ns));
    }
    for (WatchedOwner& owner : watched.owners) {
        if (owner.done) {
            continue;
        }
        OwnerState& state = states_[owner.name];
        const bool in_flight = state.done_token != state.token;
        // Decision D-45: once the owner has a region in the current
        // generation, which holds newer values, nothing is written for it
        // from an older one.
        if (!owner.final_submitted && current_has_region(owner.name)) {
            owner.done = true;
            continue;
        }
        if (owner.final_submitted) {
            owner.done = covers(state.final_on_disk, watched.identity) ||
                         (timed_out && !in_flight);
            if (!owner.done && !in_flight && !state.dirty) {
                state.dirty = true;  // the FINAL file failed: again
            }
            continue;
        }
        const bool left = has_left(watched, owner, now_mono_ns);
        if (nothing_from(base_fd, watched, owner, left, timed_out,
                         now_mono_ns)) {
            owner.done = true;
        } else if (left) {
            static_cast<void>(read_owner(watched, owner));
            state.final_source = newer(state.final_source, watched.identity);
            submit(owner.name, now_mono_ns);
            owner.final_submitted = true;
        } else if (timed_out) {
            // Still attached: what can be read is written, not marked FINAL.
            static_cast<void>(read_owner(watched, owner));
            if (state.dirty) {
                submit(owner.name, now_mono_ns);
            }
            owner.done = true;
        }
    }
}

std::vector<std::string> RetainKeeper::still_attached(
    Watched& watched, std::int64_t now_mono_ns) {
    std::vector<std::string> attached;
    for (WatchedProcess& process : watched.processes) {
        if (!proc_lock_held(watched.dir_fd,
                            proc_region_name(process.region.process))) {
            continue;
        }
        static_cast<void>(process.probe.observe(watched.dir_fd, process.region,
                                                process.heartbeat_timeout_ms,
                                                now_mono_ns));
        const std::optional<ProcFields> fields =
            read_proc_fields(process.probe.bytes());
        attached.push_back(
            process.region.process + " (pid " +
            std::to_string(fields.has_value() ? fields->pid : 0) + ")");
    }
    return attached;
}

bool RetainKeeper::keep_foreign(Watched& watched, std::int64_t now_mono_ns,
                                CheckReport& report) const {
    if (!watched.foreign_layout.has_value() && watched.dir_fd >= 0) {
        // Read through the directory the keeper holds, with the 12-byte
        // read of D-300; never mapped.
        const std::optional<std::uint32_t> version =
            header_layout_version(watched.dir_fd, tagd_uid_);
        if (version.has_value() && *version != LAYOUT_VERSION) {
            watched.foreign_layout = version;
        }
    }
    if (!watched.foreign_layout.has_value()) {
        // Same layout, or a header whose version cannot be read: the
        // timeout removes it, as section 11.3 always did.
        return false;
    }
    // A directory that cannot be listed, like a lock that cannot be tried,
    // counts as held (D-45): the generation stays until a look succeeds.
    std::optional<std::vector<LockedProcess>> locked =
        locked_processes(watched.dir_fd);
    if (!locked.has_value() || !locked->empty()) {
        if (!watched.kept) {
            watched.kept = true;
            RetiredGeneration retired;
            retired.generation = watched.generation;
            retired.kept = true;
            retired.layout_version = *watched.foreign_layout;
            if (!locked.has_value()) {
                retired.holders.push_back(
                    {.process = "", .lock_unknown = true});
            } else {
                for (LockedProcess& process : *locked) {
                    retired.holders.push_back(
                        {.process = std::move(process.process),
                         .lock_unknown = process.lock_unknown});
                }
            }
            report.retired.push_back(std::move(retired));
        }
        return true;
    }
    if (watched.kept) {
        // Its last lock is gone: the removal starts now, and the bound of
        // section 3.3 counts from here, not from the retirement (D-304).
        // Once, on this transition only.
        watched.kept = false;
        watched.was_kept = true;
        watched.retired_mono_ns = now_mono_ns - RETIRED_TIMEOUT_NS;
    }
    return false;
}

void RetainKeeper::forget_counts(std::vector<UnconsumedQueue>& queues) {
    for (UnconsumedQueue& queue : queues) {
        queue.known = false;
        queue.first = 0;
        queue.end = 0;
        queue.records = 0;
    }
}

void RetainKeeper::remove_done(int base_fd, std::int64_t now_mono_ns,
                               CheckReport& report) {
    std::erase_if(retired_, [&](const std::unique_ptr<Watched>& watched) {
        const bool timed_out =
            now_mono_ns - watched->retired_mono_ns >= RETIRED_TIMEOUT_NS;
        const bool owners_done = std::ranges::all_of(
            watched->owners,
            [](const WatchedOwner& owner) { return owner.done; });
        const std::string name = generation_dir_name(watched->generation);
        if (!owners_done || (!timed_out && has_live_process(base_fd, name))) {
            return false;
        }
        if (timed_out && keep_foreign(*watched, now_mono_ns, report)) {
            return false;
        }
        // Something in it cannot be removed (section 3.3, for example a
        // directory another user filled): it stays until the next boot.
        const bool give_up =
            now_mono_ns - watched->retired_mono_ns >= 2 * RETIRED_TIMEOUT_NS;
        RetiredGeneration retired;
        retired.generation = watched->generation;
        retired.timed_out = timed_out;
        if (watched->was_kept) {
            // Removed because its processes left, not by the timeout; its
            // header is of another version, so nothing is read from it.
            retired.timed_out = false;
            retired.was_kept = true;
            retired.layout_version = watched->foreign_layout.value_or(0);
        } else if (timed_out) {
            retired.still_attached = still_attached(*watched, now_mono_ns);
        }
        // Unlinked, never truncated: mappings that processes and observers
        // still hold stay valid, and go with them.
        // Counted before the files go; reported once, with the removal or
        // the abandonment.
        std::vector<UnconsumedQueue> unconsumed =
            unconsumed_records(*watched, now_mono_ns);
        retired.removed = remove_generation(base_fd, name);
        const bool removed = retired.removed;
        retired.abandoned = !removed && give_up;
        if (retired.abandoned) {
            // The records stay with the files, until the next boot: what is
            // left of them then cannot be told.
            forget_counts(unconsumed);
        }
        if (removed || retired.abandoned) {
            retired.unconsumed = std::move(unconsumed);
        }
        if (removed || retired.abandoned || !watched->removal_reported) {
            watched->removal_reported = true;
            report.retired.push_back(std::move(retired));
        }
        return removed || give_up;
    });
}

bool RetainKeeper::adopt_moved_values() {
    bool complete = true;
    for (const WatchedOwner& owner : current_->owners) {
        // An owner with a region restored its values at attach, and its
        // records are read at every check.
        if (current_has_region(owner.name)) {
            continue;
        }
        std::vector<WantedValue> wanted;
        wanted.reserve(owner.tags.size());
        for (const RetainedTag& tag : owner.tags) {
            wanted.push_back({tag.name, tag.type});
        }
        const LoadedValues loaded = loaded_for(owner.name, wanted);
        complete = complete && loaded.complete;
        OwnerState& state = states_[owner.name];
        // Review D2 of #93: from a look that did not see every file nothing
        // is taken; an older value would stay for good. Rejected files are
        // still reported.
        for (std::size_t i = 0; loaded.complete && i < loaded.values.size();
             ++i) {
            const std::optional<RetainedValue>& value = loaded.values[i];
            const RetainSource& source = loaded.sources.at(i);
            if (!value.has_value() || source.own) {
                continue;
            }
            // Review B3: marked as taken from another owner, and whether
            // that file was FINAL; review B2: as old as that file.
            RetainedValue taken = *value;
            taken.adopted = true;
            taken.source_not_final = taken.source_not_final || !source.final;
            // Decision D-279: where the own file holds the tag too, the
            // other file is provably later than it (`load_retained`), and
            // the owner's value here is the own file's: no generation is
            // retired and the owner has no region. It is replaced.
            const bool own_has =
                loaded.own.has_value() &&
                find_retained(*loaded.own, taken.name) != nullptr;
            const std::string name = taken.name;
            if (own_has) {
                state.values.insert_or_assign(name, std::move(taken));
            } else if (!state.values.try_emplace(name, std::move(taken))
                            .second) {
                continue;
            }
            state.not_written.insert_or_assign(name, source.stamp);
            state.dirty = true;
        }
        // Decision D-279: once per tag and generation, as the look that
        // took the values is (an incomplete one takes nothing).
        if (loaded.complete) {
            report_ambiguous(owner.name, wanted, loaded);
        }
        report_rejected(loaded);
    }
    return complete;
}

void RetainKeeper::remove_files_of_gone_owners() {
    if (gone_owners_removed_ || !persists() || !retired_.empty() ||
        current_ == nullptr) {
        return;
    }
    // Not before the values of tags that moved are in the files of their
    // new owners (`adopt_moved_values`, called by `check` first).
    if (!moved_values_adopted_) {
        return;
    }
    for (const WatchedOwner& owner : current_->owners) {
        const auto state = states_.find(owner.name);
        if (state != states_.end() &&
            (!state->second.values.empty() || state->second.dirty) &&
            (!state->second.has_file || state->second.dirty ||
             state->second.done_token != state->second.token)) {
            return;  // not every current owner has its file yet
        }
    }
    gone_owners_removed_ = true;
    purge_lost_tags();
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(directory_.get(), ignored);
    if (!entries.ok()) {
        return;
    }
    std::vector<std::string> gone;
    for (const std::string& entry : entries.value()) {
        const std::optional<std::string_view> owner =
            owner_of_retain_file(entry);
        if (owner.has_value() &&
            std::ranges::find(current_->owners, *owner, &WatchedOwner::name) ==
                current_->owners.end()) {
            gone.push_back(entry);
        }
    }
    // Unlinked and the directory synced by the writer thread, not here.
    if (!gone.empty()) {
        writer_->submit_removal(std::move(gone));
    }
}

void RetainKeeper::report_rejected(const LoadedValues& loaded) {
    for (const RejectedRetainFile& rejected : loaded.rejected) {
        if (rejected_seen_.insert(rejected.file).second) {
            pending_problems_.push_back({rejected.file,
                                         "ignored: " + rejected.detail,
                                         RetainProblemKind::FILE_REJECTED,
                                         {},
                                         {}});
        }
    }
}

void RetainKeeper::report_ambiguous(const std::string& owner,
                                    std::span<const WantedValue> wanted,
                                    const LoadedValues& loaded) {
    for (const AmbiguousValue& one : loaded.ambiguous) {
        const TagType type = wanted[one.wanted_index].type;
        pending_problems_.push_back(
            {owner,
             "the retain files hold the tag differently and none is "
             "provably later",
             RetainProblemKind::AMBIGUOUS_RESTORE,
             {},
             {},
             0,
             {.tag = one.kept.name,
              .kept_value = value_text(type, one.kept.value),
              .kept_file = one.kept_file,
              .kept_stamp = stamp_text(one.kept_stamp),
              .other_value = value_text(type, one.other.value),
              .other_file = one.other_file,
              .other_stamp = stamp_text(one.other_stamp)}});
    }
}

void RetainKeeper::rewrite_at_first_check() {
    // Decision D-279, migration (m2): a file written before the purge may
    // hold an old copy of a tag its owner had lost. Every file this keeper
    // keeps is written again at its first check; a value not written since
    // keeps its stamp, so no value looks newer.
    first_check_done_ = true;
    for (const WatchedOwner& owner : current_->owners) {
        const auto found = states_.find(owner.name);
        if (found != states_.end() && found->second.has_file) {
            found->second.dirty = true;
        }
    }
}

void RetainKeeper::build_pass() {
    Pass pass;
    // The tags watched keep their names for the life of the pass: the set
    // holds views of them until `names` owns its copies.
    const auto add = [&pass](const Watched& watched) {
        for (const WatchedOwner& owner : watched.owners) {
            PassOwner& entry = pass.owners[owner.name];
            for (const RetainedTag& tag : owner.tags) {
                if (entry.seen.emplace(tag.name, tag.type).second) {
                    entry.names.push_back(tag.name);
                    entry.wanted.push_back({{}, tag.type});
                }
            }
        }
    };
    if (current_ != nullptr) {
        add(*current_);
    }
    for (const std::unique_ptr<Watched>& watched : retired_) {
        add(*watched);
    }
    std::vector<OwnerWanted> owners;
    owners.reserve(pass.owners.size());
    for (auto& [name, entry] : pass.owners) {
        entry.seen.clear();
        // `names` no longer grows: the views stay valid.
        for (std::size_t tag = 0; tag < entry.names.size(); ++tag) {
            entry.wanted[tag].name = entry.names[tag];
            entry.at[entry.names[tag]].push_back(tag);
        }
        owners.push_back({name, entry.wanted});
    }
    LoadedMany many = load_retained_many(directory_.get(), tagd_uid_, owners);
    std::size_t next = 0;
    for (auto& [name, entry] : pass.owners) {
        entry.loaded = std::move(many.owners.at(next++));
    }
    pass.files_read = many.files_read;
    ops_.note_pass(many.files_read);
    pass_ = std::move(pass);
}

LoadedValues RetainKeeper::loaded_for(std::string_view owner,
                                      std::span<const WantedValue> wanted) {
    if (!pass_.has_value()) {
        build_pass();
    }
    if (!pass_.has_value()) {
        return load_retained(directory_.get(), tagd_uid_, owner, wanted);
    }
    const auto found = pass_->owners.find(owner);
    if (found == pass_->owners.end()) {
        return load_retained(directory_.get(), tagd_uid_, owner, wanted);
    }
    const PassOwner& entry = found->second;
    // Where each wanted tag is in the pass.
    std::vector<std::size_t> places(wanted.size());
    for (std::size_t tag = 0; tag < wanted.size(); ++tag) {
        const auto name = entry.at.find(wanted[tag].name);
        if (name == entry.at.end()) {
            // A tag of no generation watched (a generation just left):
            // looked up on its own.
            return load_retained(directory_.get(), tagd_uid_, owner, wanted);
        }
        const auto place =
            std::ranges::find_if(name->second, [&](std::size_t index) {
                return entry.wanted[index].type == wanted[tag].type;
            });
        if (place == name->second.end()) {
            return load_retained(directory_.get(), tagd_uid_, owner, wanted);
        }
        places[tag] = *place;
    }
    LoadedValues loaded;
    loaded.values.reserve(wanted.size());
    loaded.sources.reserve(wanted.size());
    for (const std::size_t place : places) {
        loaded.values.push_back(entry.loaded.values.at(place));
        loaded.sources.push_back(entry.loaded.sources.at(place));
    }
    loaded.own = entry.loaded.own;
    loaded.complete = entry.loaded.complete;
    loaded.rejected = entry.loaded.rejected;
    for (const AmbiguousValue& one : entry.loaded.ambiguous) {
        for (std::size_t tag = 0; tag < places.size(); ++tag) {
            if (places[tag] == one.wanted_index) {
                AmbiguousValue copy = one;
                copy.wanted_index = tag;
                loaded.ambiguous.push_back(std::move(copy));
            }
        }
    }
    return loaded;
}

void RetainKeeper::purge_lost_tags() {
    for (const WatchedOwner& owner : current_->owners) {
        const auto found = states_.find(owner.name);
        if (found == states_.end()) {
            continue;
        }
        OwnerState& state = found->second;
        std::set<std::string_view, std::less<>> owned;
        for (const RetainedTag& tag : owner.tags) {
            owned.insert(tag.name);
        }
        const std::size_t dropped =
            std::erase_if(state.values, [&owned](const auto& entry) {
                return !owned.contains(entry.first);
            });
        std::erase_if(state.not_written, [&owned](const auto& entry) {
            return !owned.contains(entry.first);
        });
        if (dropped != 0) {
            state.dirty = true;
        }
    }
}

void RetainKeeper::finish_now(int base_fd, std::uint64_t generation,
                              std::int64_t now_mono_ns, CheckReport& report) {
    static_cast<void>(watch_retired(base_fd, generation, now_mono_ns,
                                    start_retired_stamp(base_fd, generation)));
    const std::unique_ptr<Watched> watched = std::move(retired_.back());
    retired_.pop_back();
    end_pass();
    if (!persists() || watched->peers == nullptr) {
        return;
    }
    OwnNames ignored;
    load_watched(*watched, ignored);
    for (const WatchedOwner& owner : watched->owners) {
        // Decision D-45: a newer generation that holds a region of the
        // owner holds newer values; nothing is written from this one.
        // Decision D-269: nor from one the owner never attached in.
        if (newer_region_exists(base_fd, generation, owner.name, now_mono_ns) ||
            !region_made(*watched, owner)) {
            continue;
        }
        static_cast<void>(read_owner(*watched, owner));
        OwnerState& state = states_[owner.name];
        state.final_source = newer(state.final_source, watched->identity);
        submit(owner.name, now_mono_ns);
    }
    end_pass();
    // The generation is removed when this returns: its files first.
    wait_bounded(report);
    collect(now_mono_ns, report);
}

void RetainKeeper::check(int base_fd, std::int64_t now_mono_ns,
                         CheckReport& report, const RetainClockSample& sample,
                         std::span<const std::string> alive) {
    report.retain_problems.insert(report.retain_problems.end(),
                                  pending_problems_.begin(),
                                  pending_problems_.end());
    pending_problems_.clear();
    end_pass();  // each check is a pass of its own
    for (auto& [name, state] : states_) {
        state.checks_since_write =
            std::min(state.checks_since_write + 1, checks_between_writes_);
    }
    collect(now_mono_ns, report);
    if (persists() && current_ != nullptr && !first_check_done_) {
        rewrite_at_first_check();
    }
    if (persists() && current_ != nullptr) {
        read_current();
    }
    for (const std::unique_ptr<Watched>& watched : retired_) {
        finish(base_fd, *watched, now_mono_ns);
    }
    // Decision D-59, point 4: a tag that moved to an owner that has not
    // attached is on file only under its former owner, which may be in no
    // generation any more. Once no generation is retired, so that every
    // FINAL file is on disk, its value goes into the file of the new owner,
    // which is written below, before the file of the former owner is
    // removed. Once: what the former owners left does not change.
    if (persists() && current_ != nullptr && retired_.empty() &&
        !moved_values_adopted_ && now_mono_ns >= next_adoption_mono_ns_) {
        // Review E1 of #93: an incomplete look is tried again once per
        // retain interval, not at every check.
        next_adoption_mono_ns_ = now_mono_ns + interval_ns_;
        // Review B5: a look that could not see every file is tried again at
        // the next check, and no file of a gone owner is removed meanwhile.
        moved_values_adopted_ = adopt_moved_values();
        if (!moved_values_adopted_ && !adoption_reported_) {
            adoption_reported_ = true;
            report.retain_problems.push_back(
                {"retain directory",
                 "not every retain file could be read for tags that moved; "
                 "files of owners that are gone are kept",
                 RetainProblemKind::ADOPTION_INCOMPLETE,
                 {},
                 {}});
        }
    }
    for (auto& [name, state] : states_) {
        if (state.urgent && !state.urgent_since_mono_ns.has_value()) {
            state.urgent_since_mono_ns =
                last_check_mono_ns_.value_or(now_mono_ns);
        }
        if (!state.dirty || now_mono_ns < state.next_retry_mono_ns) {
            continue;
        }
        // Decision D-62: a file is handed to the writer only once
        // checks_between_writes_ checks have passed since the last one,
        // also for RETAIN_NOW; the first change after a quiet time is
        // written at once. Checks are counted, not ns, so that a check that
        // wakes late does not push the write a whole period later.
        const bool first = !state.last_write_mono_ns.has_value();
        const bool may = state.checks_since_write >= checks_between_writes_;
        if (first ||
            (may && (state.urgent || now_mono_ns - *state.last_write_mono_ns >=
                                         interval_ns_))) {
            submit(name, now_mono_ns);
        }
    }
    last_check_mono_ns_ = now_mono_ns;
    remove_done(base_fd, now_mono_ns, report);
    remove_files_of_gone_owners();
    if (persists()) {
        keep_alive(now_mono_ns, sample, alive);
    }
    end_pass();  // its memory is not held between checks
}

void RetainKeeper::keep_alive(std::int64_t now_mono_ns,
                              const RetainClockSample& sample,
                              std::span<const std::string> alive) {
    alive_last_check_.clear();
    for (const std::string& process : alive) {
        bool tripped = false;
        if (current_ready(process, tripped)) {
            alive_.see(process, sample, tripped);
            alive_last_check_.push_back({process, std::nullopt});
        }
    }
    stamp_retired(now_mono_ns, sample, alive);
    if (!alive_pending_ && alive_.due(now_mono_ns)) {
        submit_alive(now_mono_ns);
    }
}

bool RetainKeeper::current_ready(std::string_view process,
                                 bool& tripped) const {
    // Decision D-171: a process is stamped only once every `tags` region of
    // its owners with RETAIN tags is ready, so that the stamp of a process
    // that is restoring cannot come before its restore read the file.
    tripped = false;
    if (current_ == nullptr) {
        return true;
    }
    const HeaderContents& contents = current_->header->contents();
    for (const WatchedOwner& owner : current_->owners) {
        if (owner.process_index >= contents.processes.size() ||
            contents.processes[owner.process_index].name != process) {
            continue;
        }
        const auto state = states_.find(owner.name);
        if (state == states_.end() || !state->second.region_ready) {
            return false;
        }
        tripped = tripped || state->second.tripped;
    }
    return true;
}

void RetainKeeper::stamp_at_stop(std::int64_t now_mono_ns,
                                 CheckReport& report) {
    // A writer that did not finish the owner files gets nothing more.
    if (report.retain_writer_bound_reached) {
        return;
    }
    const RetainClockSample sample = ops_.clock_now();
    // The processes the last check stamped, judged again on what the stop
    // read: one that restarted since must not be stamped as it was then.
    for (const AliveSight& sight : alive_last_check_) {
        bool tripped = false;
        bool ready = false;
        if (!sight.retired.has_value()) {
            ready = current_ready(sight.process, tripped);
        } else {
            const auto watched = std::ranges::find_if(
                retired_, [&sight](const std::unique_ptr<Watched>& item) {
                    return item->generation == *sight.retired;
                });
            ready = watched != retired_.end() &&
                    retired_ready(**watched, sight.process, tripped);
        }
        if (ready) {
            alive_.see(sight.process, sample, tripped);
        }
    }
    submit_alive(now_mono_ns);
    wait_bounded(report);
    collect(now_mono_ns, report);
}

void RetainKeeper::stamp_retired(std::int64_t now_mono_ns,
                                 const RetainClockSample& sample,
                                 std::span<const std::string> alive) {
    // A process still alive in a retired generation is alive (decision
    // D-171), under the rule of the current one: stamped only once this
    // run has found every `tags` region of its owners there.
    for (const std::unique_ptr<Watched>& watched : retired_) {
        for (WatchedProcess& process : watched->processes) {
            if (std::ranges::find(alive, process.region.process) !=
                    alive.end() ||
                process.probe.observe(watched->dir_fd, process.region,
                                      process.heartbeat_timeout_ms,
                                      now_mono_ns) != DownReason::NONE) {
                continue;
            }
            bool tripped = false;
            if (!retired_ready(*watched, process.region.process, tripped)) {
                continue;
            }
            alive_.see(process.region.process, sample, tripped);
            alive_last_check_.push_back(
                {process.region.process, watched->generation});
        }
    }
}

bool RetainKeeper::retired_ready(const Watched& watched,
                                 std::string_view process, bool& tripped) {
    tripped = false;
    if (watched.header == nullptr || watched.peers == nullptr) {
        return false;
    }
    const HeaderContents& contents = watched.header->contents();
    for (const WatchedOwner& owner : watched.owners) {
        if (owner.tags.empty() ||
            owner.process_index >= contents.processes.size() ||
            contents.processes[owner.process_index].name != process) {
            continue;
        }
        const std::size_t slot = watched.peers->tags_slot(owner.index);
        static_cast<void>(watched.peers->look_now(watched.dir_fd, slot));
        const std::span<std::byte> tags = watched.peers->bytes(slot);
        if (tags.empty()) {
            return false;
        }
        // Not judged against the files as in the current generation: every
        // record restored BAD there counts, the safe side.
        for (const RetainedTag& tag : owner.tags) {
            const std::size_t offset =
                sizeof(RegionHeader) +
                (std::size_t{tag.slot} * sizeof(TagRecord));
            RecordCopy copy;
            if (fits(tags.size(), offset, sizeof(TagRecord)) &&
                read_record(shared_at<TagRecord>(tags, offset), copy) &&
                copy.type == to_raw(tag.type) &&
                bound_restore(copy, tag.type)) {
                tripped = true;
            }
        }
    }
    return true;
}

void RetainKeeper::submit_alive(std::int64_t now_mono_ns) {
    // Decision D-171: a process that is in no watched generation is
    // dropped; the others are kept, also those not yet seen alive.
    alive_.keep_only([this](std::string_view process) {
        const auto listed = [process](const Watched& watched) {
            if (watched.header == nullptr) {
                return false;
            }
            return std::ranges::any_of(watched.header->contents().processes,
                                       [process](const ProcessInfo& info) {
                                           return info.name == process;
                                       });
        };
        return (current_ != nullptr && listed(*current_)) ||
               std::ranges::any_of(retired_, [&listed](const auto& watched) {
                   return listed(*watched);
               });
    });
    writer_->submit_alive(alive_.file(ops_.clock_now()));
    alive_.submitted(now_mono_ns);
    alive_pending_ = true;
}

void RetainKeeper::note_alive_done(const RetainWriter::Done& done,
                                   CheckReport& report) {
    alive_pending_ = false;
    if (done.written) {
        alive_failing_ = false;
        return;
    }
    // Decision D-171: never fatal; tried again a period after the last
    // hand-over, and reported once until a write succeeds.
    alive_.failed();
    ++alive_failures_;
    if (!alive_failing_) {
        alive_failing_ = true;
        report.retain_problems.push_back(
            {std::string(ALIVE_FILE_NAME),
             "cannot write: " + done.detail + " (failures since start: " +
                 std::to_string(alive_failures_) + ")",
             RetainProblemKind::ALIVE_WRITE_FAILED,
             {},
             {}});
    }
}

void RetainKeeper::flush(CheckReport& report) {
    const std::int64_t now = monotonic_ns();
    if (!persists()) {
        return;
    }
    if (current_ != nullptr) {
        read_current();
    }
    for (auto& [name, state] : states_) {
        if (state.dirty) {
            submit(name, now);
        }
    }
    wait_bounded(report);
    collect(now, report);
    // Decision D-171: after the owner files.
    stamp_at_stop(now, report);
    // Review E2 of #93: the names that fit one log value, and the count.
    std::string unsaved;
    std::size_t count = 0;
    bool cut = false;
    for (const auto& [name, state] : states_) {
        if (!state.dirty && state.done_token == state.token) {
            continue;
        }
        ++count;
        const std::string next = (unsaved.empty() ? "" : ", ") + name;
        if (cut || unsaved.size() + next.size() > UNSAVED_NAMES_BYTES) {
            cut = true;
            continue;
        }
        unsaved += next;
    }
    if (count == 0) {
        note_alive_unsaved(report);
        return;
    }
    if (cut) {
        unsaved += ", ...";
    }
    RetainProblem problem{"retained values",
                          "not saved at the stop",
                          RetainProblemKind::UNSAVED_AT_EXIT,
                          unsaved,
                          "",
                          count};
    if (report.retain_writer_bound_reached) {
        // Review N7: one record, naming the owner whose file is still being
        // written and the file of it that stays.
        const std::string writing = writer_->in_flight();
        problem.detail = "a retain file was still being written at the stop";
        if (!writing.empty()) {
            problem.subject = writing;
            // Review D4 of #93: from memory, never from the storage that
            // just failed to finish a write.
            const auto state = states_.find(writing);
            const std::optional<std::int64_t> kept =
                state != states_.end() ? state->second.written_time_on_disk
                                       : std::nullopt;
            problem.kept_written_time_ns =
                kept.has_value() ? std::to_string(*kept) : std::string("none");
        }
    }
    report.retain_problems.push_back(std::move(problem));
}

void RetainKeeper::note_alive_unsaved(CheckReport& report) const {
    if (report.retain_writer_bound_reached &&
        writer_->in_flight() == ALIVE_FILE_NAME) {
        report.retain_problems.push_back(
            {std::string(ALIVE_FILE_NAME),
             "the alive file was still being written at the stop; the one "
             "before it stays, with older stamps",
             RetainProblemKind::ALIVE_UNSAVED_AT_EXIT,
             {},
             {}});
    }
}

void RetainKeeper::wait_bounded(CheckReport& report) {
    if (!writer_->wait_idle(RETAIN_WAIT_LIMIT)) {
        report.retain_writer_bound_reached = true;
        report.retain_problems.push_back(
            {"retain writer",
             "files not written within " +
                 std::to_string(RETAIN_WAIT_LIMIT.count()) + " ms",
             RetainProblemKind::WRITER_BOUND,
             {},
             {}});
    }
}

void RetainKeeper::wait_written(CheckReport& report) {
    if (persists()) {
        wait_bounded(report);
        collect(monotonic_ns(), report);
    }
}

std::vector<std::uint64_t> RetainKeeper::retired() const {
    std::vector<std::uint64_t> generations;
    generations.reserve(retired_.size());
    for (const std::unique_ptr<Watched>& watched : retired_) {
        generations.push_back(watched->generation);
    }
    std::ranges::sort(generations);
    return generations;
}

std::uint64_t RetainKeeper::refusals(std::vector<RegionRefusal>& procs,
                                     RegionRefusal& latest_tags) {
    std::uint64_t tags = 0;
    const auto add = [&](Watched& watched) {
        for (const WatchedProcess& process : watched.processes) {
            if (const int error = process.probe.refused_errno(); error != 0) {
                procs.push_back(
                    {.generation = watched.generation,
                     .kind = SCADA_REGION_PROC,
                     .index = process.region.process_index,
                     .error = error,
                     .name = proc_region_name(process.region.process),
                     .process = process.region.process});
            }
        }
        if (!watched.peers) {
            return;
        }
        const MapRefusals peers = watched.peers->refusals();
        if (peers.refused_now != 0) {
            tags += peers.refused_now;
            latest_tags = {.generation = watched.generation,
                           .kind = peers.last_kind,
                           .index = peers.last_index,
                           .error = peers.last_errno,
                           .name = {},
                           .process = {}};
            // The keeper asks only for `tags` regions (`want`), by owner.
            const HeaderContents& contents = watched.header->contents();
            if (peers.last_index < contents.owners.size()) {
                const OwnerInfo& owner = contents.owners[peers.last_index];
                latest_tags.name = tags_region_name(owner.name);
                if (owner.process_index < contents.processes.size()) {
                    latest_tags.process =
                        contents.processes[owner.process_index].name;
                }
            }
        }
    };
    if (current_) {
        add(*current_);
    }
    for (const std::unique_ptr<Watched>& watched : retired_) {
        add(*watched);
    }
    return tags;
}

}  // namespace scada::tag
