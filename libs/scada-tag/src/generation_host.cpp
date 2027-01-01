#include "scada/tag/generation_host.h"

#include "alive_file.h"
#include "attachment.h"
#include "change_ring.h"
#include "header_view.h"
#include "layout.h"
#include "proc_region.h"
#include "queue_region.h"
#include "region_file.h"
#include "resolved_tag_set.h"
#include "retain_file.h"
#include "retain_keeper.h"
#include "shared_memory.h"
#include "tag_record.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/header_builder.h"
#include "scada/tag/liveness.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <fcntl.h>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): renameat is declared here, not in <cstdio>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_nanosleep is declared here, not in <ctime>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::tag {

namespace {

constexpr std::int64_t NANOSECONDS_PER_MS = 1'000'000;
constexpr std::int64_t NANOSECONDS_PER_SECOND = 1'000'000'000;

// Sleeps `pause_ns` (>= 0) on CLOCK_MONOTONIC; never asked to stop: false.
bool sleep_for(std::int64_t pause_ns) noexcept {
    timespec pause{};
    pause.tv_sec = static_cast<std::time_t>(pause_ns / NANOSECONDS_PER_SECOND);
    // Below one second, which fits every `long`.
    pause.tv_nsec = static_cast<long>(pause_ns % NANOSECONDS_PER_SECOND);
    static_cast<void>(::clock_nanosleep(CLOCK_MONOTONIC, 0, &pause, nullptr));
    return false;
}

// Mode of a generation directory between mkdir and the explicit chmod.
constexpr mode_t DIRECTORY_CREATION_MODE = 0700;

// Only the permission bits, the set-id bits and the sticky bit of a mode.
constexpr mode_t MODE_BITS = 07777;

// Longest target of `current` that can be a generation name: "gen-" and 20
// digits. A longer target is not one.
constexpr std::size_t MAX_LINK_TARGET = 64;

constexpr std::size_t GLOBAL_HEADER_OFFSET = sizeof(RegionHeader);

constexpr int OPEN_DIRECTORY = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

// One process of the generation, as the liveness check sees it.
struct Peer {
    ProcRegionParameters region;
    std::uint32_t heartbeat_timeout_ms = 0;
    std::size_t entry_offset = 0;  // of its ProcessEntry in `header`
    bool self = false;             // scada-tagd itself
    ProcProbe probe;
    // The late-heartbeat count seen at the previous check, and the mapping
    // it was seen in; nothing before the first sample of a mapping.
    std::optional<std::uint32_t> late_seen;
    std::uint64_t late_mapping = 0;
    // The same for the count of lives (`starts`), sampled only while the
    // process is up.
    std::optional<std::uint32_t> starts_seen;
    std::uint64_t starts_mapping = 0;
    // Checks that found the process up after it was down since the last
    // sample of `starts`: each is a life seen as down and up. Kept when a
    // check finds it up but cannot sample (it left RUNNING in between).
    std::uint32_t ups_since_sample = 0;
    // Down at the latest check.
    bool down = true;
};

// One reliable queue, as the liveness check sees it (issue #53).
struct WatchedQueue {
    std::string name;
    RegionIdentity identity;
    std::uint32_t capacity = 0;
    std::size_t queue_id = 0;
    std::uint16_t consumer_process = 0;
    std::uint16_t producer_process = 0;
    // EVENTS and CMD: a missing file is reported (issue #53).
    bool report_missing = false;
    // The queue region, mapped read-only, without its descriptor: a
    // generation may have 4,096 queues.
    std::optional<OpenedRegion> region;
    // Broken at the last check that could judge it.
    bool broken = false;
    // The errno of the refused mapping at the latest check, or 0 (D-271).
    int refused_errno = 0;
    // Checks in a row without a usable file while the producer was not
    // down, and whether that was reported.
    std::uint32_t missing_checks = 0;
    bool missing_reported = false;
    // The file seen at the latest check that found one, and its
    // `write_seq` then; kept while the name is missing, so that a file
    // created anew is told from the old one (issue #53).
    bool file_seen = false;
    dev_t last_device = 0;
    ino_t last_inode = 0;
    std::uint64_t last_written = 0;
    // The consumer's cursor at that check, if it was readable.
    bool last_cursor_known = false;
    std::uint64_t last_cursor = 0;
};

// Checks in a row without a queue file after which it is reported.
constexpr std::uint32_t MISSING_CHECKS_REPORTED = 2;

// Keeps `region` mapped to the file `name` of the directory open as
// `dir_fd`, as ProcProbe does for `proc` regions: drops the mapping when the
// name is gone, refers to another file or the file was shrunk (section
// 3.3), and maps the file again if it passes the checks of section 3.1.
// True if a mapping is held afterwards. `refused_errno` gets the errno of a
// refused mapping (section 3.3, `open_region`'s `os_error`), or 0 (D-271).
bool follow_region(int dir_fd, const std::string& name,
                   const RegionIdentity& identity,
                   std::optional<OpenedRegion>& region, int& refused_errno) {
    refused_errno = 0;
    struct stat info {};
    if (::fstatat(dir_fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        region.reset();
        return false;
    }
    if (region.has_value() &&
        (info.st_dev != region->device || info.st_ino != region->inode ||
         info.st_size < 0 ||
         static_cast<std::uint64_t>(info.st_size) != identity.size_bytes)) {
        region.reset();
    }
    if (region.has_value()) {
        return true;
    }
    std::string ignored;
    Result<OpenedRegion> opened = open_region(
        dir_fd, name, identity, MapAccess::READ_ONLY, ignored, &refused_errno);
    if (!opened.ok()) {
        return false;
    }
    region = std::move(opened).value();
    region->file.reset();
    return true;
}

// Region file names of the generation, each with the user that writes it.
using ExpectedEntries = std::map<std::string, std::uint32_t, std::less<>>;

// The generation directory with `header` mapped read-write.
struct OpenGeneration {
    std::uint64_t generation = 0;
    Fd directory;
    MappedRegion header;
};

Fd open_directory_at(int dir_fd, const std::string& name) {
    return open_at(dir_fd, name, OPEN_DIRECTORY);
}

// The generation `current` points to. Nothing if there is no `current` or
// its target is not a generation name, which `notes` then says. An error if
// `current` is not a symbolic link: only scada-tagd can create entries in
// the base directory, so this is damage a person has to look at.
Result<std::optional<std::uint64_t>> read_current(
    int base_fd, std::vector<std::string>& notes, std::string& detail) {
    std::array<char, MAX_LINK_TARGET> target{};
    const std::string link(CURRENT_LINK_NAME);
    const ssize_t length =
        ::readlinkat(base_fd, link.c_str(), target.data(), target.size());
    if (length < 0) {
        if (errno == ENOENT) {
            return std::optional<std::uint64_t>();
        }
        detail = "cannot read the link current: " + errno_text(errno);
        return errno == EINVAL
                   ? Status(StatusCode::FAILED_PRECONDITION,
                            "current is not a symbolic link")
                   : Status(StatusCode::IO_ERROR, "cannot read current");
    }
    // In range: readlinkat returns at most the size of the buffer.
    const std::string_view name(target.data(),
                                static_cast<std::size_t>(length));
    const std::optional<std::uint64_t> generation =
        name.size() < target.size() ? parse_generation_dir_name(name)
                                    : std::nullopt;
    if (!generation.has_value()) {
        notes.emplace_back("current does not point to a generation");
    }
    return generation;
}

// The bytes all regions of the tag set take together.
std::uint64_t total_region_bytes(const TagSet& tag_set,
                                 const ResolvedTagSet& resolved,
                                 std::size_t header_bytes) {
    std::uint64_t total = header_bytes;
    total +=
        resolved.processes.size() * proc_region_size(resolved.queues.size());
    for (const ResolvedOwner& owner : resolved.owners) {
        total += tags_region_size(owner.tag_count);
        if (owner.string_slots != 0) {
            total += strings_region_size(owner.string_slots);
        }
        total += changes_region_size(
            tag_set.owners.at(owner.definition).change_ring_capacity);
    }
    for (const ResolvedQueue& queue : resolved.queues) {
        total += queue_region_size(tag_set.queues.at(queue.definition).capacity,
                                   queue_record_size(queue.kind));
    }
    return total;
}

// Fails unless the file system of the base directory has room for every
// region of the generation, so that a generation is not published whose
// processes then cannot attach.
Status check_room(int base_fd, std::uint64_t needed, std::string& detail) {
    struct statvfs info {};
    if (::fstatvfs(base_fd, &info) != 0) {
        detail = "cannot examine the file system of the base directory: " +
                 errno_text(errno);
        return {StatusCode::IO_ERROR, "cannot examine the file system"};
    }
    const std::uint64_t blocks = info.f_bavail;
    const std::uint64_t block_size = info.f_frsize;
    // The product of two values from the operating system: checked.
    const bool overflows =
        block_size != 0 &&
        blocks > std::numeric_limits<std::uint64_t>::max() / block_size;
    if (!overflows && blocks * block_size < needed) {
        detail = "the regions need " + std::to_string(needed) +
                 " bytes, the file system of the base directory has " +
                 std::to_string(blocks * block_size) + " bytes free";
        return {StatusCode::RESOURCE_EXHAUSTED,
                "no room for the regions of the generation"};
    }
    return {};
}

RegionIdentity header_identity(std::uint64_t generation, std::size_t size,
                               std::uint32_t tagd_uid) {
    RegionIdentity identity;
    identity.kind = RegionKind::HEADER;
    identity.generation = generation;
    identity.size_bytes = size;
    identity.owner_index = 0;
    identity.queue_id = NO_QUEUE_ID;
    identity.uid = tagd_uid;
    return identity;
}

// The offset of the ProcessEntry of process `index` in a header image.
std::size_t process_entry_offset(std::span<const std::byte> image,
                                 std::size_t index) {
    const auto global = copy_from<GlobalHeader>(image, GLOBAL_HEADER_OFFSET);
    // The image was built by this library: the offset is in range.
    return static_cast<std::size_t>(global.process_table_offset) +
           (index * sizeof(ProcessEntry));
}

// Tries to reuse the generation `generation` (section 11.1, step 2).
// `image` is the header this library builds for the tag set, with
// generation `generation` and creation time 0. Nothing, with the reason in
// `notes`, if the generation cannot be reused.
std::optional<OpenGeneration> try_reuse(int base_fd, std::uint64_t generation,
                                        const HeaderImage& image,
                                        std::size_t process_count,
                                        std::uint32_t tagd_uid,
                                        std::vector<std::string>& notes) {
    const std::string name = generation_dir_name(generation);
    const auto refuse = [&](const std::string& why) {
        notes.push_back(name + " is not reused: " + why);
        return std::optional<OpenGeneration>();
    };

    OpenGeneration open;
    open.generation = generation;
    open.directory = open_directory_at(base_fd, name);
    if (!open.directory.valid()) {
        return refuse("cannot open the directory: " + errno_text(errno));
    }
    struct stat info {};
    if (::fstat(open.directory.get(), &info) != 0 || info.st_uid != tagd_uid ||
        (info.st_mode & MODE_BITS) != GENERATION_DIR_MODE) {
        return refuse("the directory has the wrong owner or mode");
    }

    std::string detail;
    Result<OpenedRegion> header =
        open_region(open.directory.get(), HEADER_REGION_NAME,
                    header_identity(generation, image.bytes.size(), tagd_uid),
                    MapAccess::READ_WRITE, detail);
    if (!header.ok()) {
        return refuse(detail);
    }
    const std::span<std::byte> bytes = header.value().memory.bytes();
    auto& global = shared_at<GlobalHeader>(bytes, GLOBAL_HEADER_OFFSET);
    if (load_shared(global.state, std::memory_order_acquire) !=
        to_raw(GenerationState::RUNNING)) {
        return refuse("its state is not RUNNING");
    }
    if (global.config_hash != image.config_hash) {
        return refuse("the tag set changed");
    }

    // The whole header must be the one this library builds for the tag set:
    // an equal hash over a header of another build of the library, or over
    // a damaged one, is not enough. Nobody writes the header now, because
    // this process holds the lock on the base directory. The fields that
    // differ by design are set to what the image has.
    std::vector<std::byte> snapshot(bytes.begin(), bytes.end());
    copy_to(snapshot, offsetof(RegionHeader, ready), std::uint32_t{0});
    copy_to(snapshot, GLOBAL_HEADER_OFFSET + offsetof(GlobalHeader, state),
            to_raw(GenerationState::BUILDING));
    copy_to(snapshot,
            GLOBAL_HEADER_OFFSET + offsetof(GlobalHeader, created_time_ns),
            std::int64_t{0});
    for (std::size_t i = 0; i < process_count; ++i) {
        copy_to(
            snapshot,
            process_entry_offset(image.bytes, i) + offsetof(ProcessEntry, down),
            std::uint32_t{0});
    }
    if (!std::ranges::equal(snapshot, image.bytes)) {
        return refuse("its header is not the one this tag set builds");
    }
    open.header = std::move(header.value().memory);
    return open;
}

// Adds the note `make()` gives to `notes`; false if it was dropped. After
// the switch of `current` nothing may fail (#331, D-262): a note that
// cannot be had for want of memory is dropped, as the note only reports.
template <typename Make>
bool add_note(std::vector<std::string>& notes, const Make& make) noexcept {
    try {
        notes.push_back(make());
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// The generation `current` points to, made ready to be set RETIRING once
// `current` no longer points to it (section 11.3, step 1): its header
// mapped, or why not. Everything that can fail for want of memory happens
// here, before the switch (D-262).
struct RetireTarget {
    std::string name;
    std::optional<MappedRegion> header;
    std::string why_not;  // when `header` is empty
};

RetireTarget prepare_retire(int base_fd, std::uint64_t generation,
                            std::uint32_t tagd_uid) {
    RetireTarget target{.name = generation_dir_name(generation),
                        .header = std::nullopt,
                        .why_not = {}};
    const Fd directory = open_directory_at(base_fd, target.name);
    struct stat info {};
    const Fd file =
        directory.valid()
            ? open_at(directory.get(), std::string(HEADER_REGION_NAME),
                      O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)
            : Fd();
    const std::size_t needed = sizeof(RegionHeader) + sizeof(GlobalHeader);
    if (!file.valid() || ::fstat(file.get(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_uid != tagd_uid || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) < needed) {
        target.why_not = "no usable header";
        return target;
    }
    Result<MappedRegion> memory =
        MappedRegion::map(file.get(), needed, MapAccess::READ_WRITE);
    if (!memory.ok()) {
        target.why_not = "cannot map";
        return target;
    }
    auto& region = shared_at<RegionHeader>(memory.value().bytes(), 0);
    if (load_shared(region.ready, std::memory_order_acquire) != 1U ||
        region.magic != REGION_MAGIC ||
        region.layout_version != LAYOUT_VERSION ||
        region.kind != to_raw(RegionKind::HEADER) ||
        region.generation != generation) {
        target.why_not = "another layout";
        return target;
    }
    target.header = std::move(memory).value();
    return target;
}

// Sets the generation of `target`, which `current` no longer points to, to
// RETIRING. Best effort: a header that cannot be used is left alone and
// `notes` says so. Called after the switch: it cannot fail.
void retire(RetireTarget& target, std::vector<std::string>& notes) noexcept {
    if (!target.header.has_value()) {
        add_note(notes, [&] {
            return target.name +
                   " could not be set to RETIRING: " + target.why_not;
        });
        return;
    }
    HeaderView::set_retiring(target.header->bytes());
    add_note(notes, [&] { return target.name + " is set to RETIRING"; });
}

// Points `current` at the generation directory `target`: a symbolic link
// under a temporary name, renamed over `current` (section 11.1, step 3).
Status switch_current(int base_fd, const std::string& target,
                      std::string& detail) {
    const std::string temporary = temporary_name(CURRENT_LINK_NAME, ::getpid());
    const std::string link(CURRENT_LINK_NAME);
    static_cast<void>(::unlinkat(base_fd, temporary.c_str(), 0));
    if (::symlinkat(target.c_str(), base_fd, temporary.c_str()) != 0) {
        detail =
            "cannot create the link " + temporary + ": " + errno_text(errno);
        return {StatusCode::IO_ERROR, "cannot create the link current"};
    }
    if (::renameat(base_fd, temporary.c_str(), base_fd, link.c_str()) != 0) {
        detail = "cannot switch current: " + errno_text(errno);
        static_cast<void>(::unlinkat(base_fd, temporary.c_str(), 0));
        return {StatusCode::IO_ERROR, "cannot switch current"};
    }
    return {};
}

// Removes what earlier runs left in the base directory (section 11.1, step
// 3) and returns the highest generation number seen, `current` included.
//
// Before a generation without a live process is removed, `finish` is called
// with its number, so that the retained values written there are kept
// (decision D-45).
Result<std::uint64_t> clean_base_directory(
    int base_fd, std::optional<std::uint64_t> current,
    const std::function<void(std::uint64_t)>& finish,
    std::vector<std::string>& notes, std::string& detail) {
    const Result<std::vector<std::string>> entries =
        list_directory(base_fd, detail);
    if (!entries.ok()) {
        return entries.status();
    }
    std::uint64_t highest = current.value_or(0);
    for (const std::string& entry : entries.value()) {
        if (is_temporary_name_of(entry, CURRENT_LINK_NAME)) {
            // Only scada-tagd writes here, and this instance holds the lock.
            static_cast<void>(::unlinkat(base_fd, entry.c_str(), 0));
            continue;
        }
        const std::optional<std::uint64_t> generation =
            parse_generation_dir_name(entry);
        if (!generation.has_value()) {
            continue;
        }
        highest = std::max(highest, *generation);
        if (generation == current) {
            continue;
        }
        if (has_live_process(base_fd, entry)) {
            notes.push_back(entry + " stays: a process is attached to it");
            continue;
        }
        finish(*generation);
        if (remove_generation(base_fd, entry)) {
            notes.push_back(entry + " was removed");
        } else {
            notes.push_back(entry + " could not be removed");
        }
    }
    return highest;
}

// Creates the generation directory `name` with the mode and group of
// section 3.1 and returns it open.
Result<Fd> create_generation_directory(int base_fd, const std::string& name,
                                       std::string& detail) {
    if (::mkdirat(base_fd, name.c_str(), DIRECTORY_CREATION_MODE) != 0) {
        detail = "cannot create " + name + ": " + errno_text(errno);
        return Status(StatusCode::IO_ERROR,
                      "cannot create the generation directory");
    }
    Fd directory = open_directory_at(base_fd, name);
    struct stat base {};
    struct stat created {};
    // The mode is set explicitly: mkdir reduced it by the umask. The group
    // is inherited from the base directory, which is set-group-id; if a file
    // system does not do that, it is set here.
    if (!directory.valid() || ::fstat(base_fd, &base) != 0 ||
        ::fstat(directory.get(), &created) != 0 ||
        (created.st_gid != base.st_gid &&
         ::fchown(directory.get(), static_cast<uid_t>(-1), base.st_gid) != 0) ||
        ::fchmod(directory.get(), GENERATION_DIR_MODE) != 0) {
        detail = "cannot set up " + name + ": " + errno_text(errno);
        static_cast<void>(::unlinkat(base_fd, name.c_str(), AT_REMOVEDIR));
        return Status(StatusCode::IO_ERROR,
                      "cannot set up the generation directory");
    }
    return directory;
}

// Builds the generation `generation` and, with `switch_now`, switches
// `current` to it (section 11.1, step 3). On an error nothing of it stays.
// Without `switch_now` the caller switches once its own region is attached
// (a change while running, section 11.3, step 1; decision D-228).
//
// Every process but scada-tagd starts down: none has attached to a new
// generation (section 10.1, region missing). A process that attaches before
// the first liveness check, which it can as soon as `current` is switched,
// is then a change and is reported as up (decision D-38).
Result<OpenGeneration> create_generation(int base_fd, std::uint64_t generation,
                                         const TagSet& tag_set,
                                         const ResolvedTagSet& resolved,
                                         std::uint32_t tagd_uid,
                                         std::string& detail, bool switch_now) {
    Result<HeaderImage> image = build_header(
        tag_set, {.generation = generation, .created_time_ns = realtime_ns()},
        detail);
    if (!image.ok()) {
        return image.status();
    }
    const std::string name = generation_dir_name(generation);
    Result<Fd> directory = create_generation_directory(base_fd, name, detail);
    if (!directory.ok()) {
        return directory.status();
    }
    OpenGeneration open;
    open.generation = generation;
    open.directory = std::move(directory).value();

    const auto build = [&]() -> Status {
        Result<RegionBuilder> builder = RegionBuilder::create(
            open.directory.get(), HEADER_REGION_NAME,
            header_identity(generation, image.value().bytes.size(), tagd_uid),
            detail);
        if (!builder.ok()) {
            return builder.status();
        }
        // The image starts with the same RegionHeader the builder wrote,
        // `ready` 0, and has state BUILDING.
        std::ranges::copy(image.value().bytes, builder.value().bytes().begin());
        for (std::size_t i = 0; i < resolved.processes.size(); ++i) {
            if (tag_set.processes.at(resolved.processes[i]).name !=
                TAGD_PROCESS_NAME) {
                copy_to(builder.value().bytes(),
                        process_entry_offset(image.value().bytes, i) +
                            offsetof(ProcessEntry, down),
                        std::uint32_t{1});
            }
        }
        Result<RegionBuilder::Published> published =
            builder.value().publish(detail);
        if (!published.ok()) {
            return published.status();
        }
        open.header = std::move(published.value().memory);
        store_shared(
            shared_at<GlobalHeader>(open.header.bytes(), GLOBAL_HEADER_OFFSET)
                .state,
            to_raw(GenerationState::RUNNING), std::memory_order_release);
        return switch_now ? switch_current(base_fd, name, detail) : Status{};
    };
    Status built;
    try {
        built = build();
    } catch (const std::bad_alloc&) {
        // Before the switch: nothing of it may stay (#331, D-262).
        built = Status(StatusCode::RESOURCE_EXHAUSTED,
                       "out of memory while building the generation");
    }
    if (!built.ok()) {
        open.header.reset();
        open.directory.reset();
        static_cast<void>(remove_generation(base_fd, name));
        return built;
    }
    return open;
}

// The name of the region a temporary name belongs to: ".tmp.<name>.<pid>"
// gives "<name>". Empty if `entry` is not a temporary name.
std::string_view region_of_temporary(std::string_view entry) noexcept {
    if (!entry.starts_with(TEMPORARY_PREFIX)) {
        return {};
    }
    entry.remove_prefix(TEMPORARY_PREFIX.size());
    const std::size_t dot = entry.rfind('.');
    if (dot == std::string_view::npos) {
        return {};
    }
    const std::string_view name = entry.substr(0, dot);
    // The exact form, digits included, is checked by the caller with
    // is_temporary_name_of.
    return name;
}

// `tag_set` resolved, with its process `tagd` checked against `tagd_uid`
// (section 11.1). `self` is then that process. INVALID_ARGUMENT and the
// codes of `resolve` otherwise.
Result<ResolvedTagSet> checked_tag_set(const TagSet& tag_set,
                                       std::uint32_t tagd_uid,
                                       const ProcessDefinition*& self,
                                       std::string& detail) {
    Result<ResolvedTagSet> resolved = resolve(tag_set, detail);
    if (!resolved.ok()) {
        return resolved.status();
    }
    const auto found = std::ranges::find_if(
        tag_set.processes, [](const ProcessDefinition& process) {
            return process.name == TAGD_PROCESS_NAME;
        });
    if (found == tag_set.processes.end()) {
        detail = "the tag set has no process named tagd";
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the tag set has no process for scada-tagd");
    }
    if (found->uid != tagd_uid) {
        detail = "the process tagd has uid " + std::to_string(found->uid) +
                 " in the tag set, but scada-tagd runs as user " +
                 std::to_string(tagd_uid);
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the tag set names another user for scada-tagd");
    }
    self = &*found;
    return resolved;
}

// The highest generation number among the directories of the base
// directory, at least `current`.
Result<std::uint64_t> highest_generation(int base_fd, std::uint64_t current,
                                         std::string& detail) {
    const Result<std::vector<std::string>> entries =
        list_directory(base_fd, detail);
    if (!entries.ok()) {
        return entries.status();
    }
    std::uint64_t highest = current;
    for (const std::string& entry : entries.value()) {
        if (const std::optional<std::uint64_t> generation =
                parse_generation_dir_name(entry)) {
            highest = std::max(highest, *generation);
        }
    }
    return highest;
}

}  // namespace

// One tag of the owner `tagd`: where its record is, and what its change
// entries name (decision D-232).
struct OwnTag {
    std::uint32_t handle = 0;
    std::uint32_t slot = 0;
    TagType type = TagType::UINT64;
};

// The two tags `scada-tagd` writes (configuration schemas 12.5, 13.5).
struct OwnConfigTags {
    OwnTag config_id;
    OwnTag config_state;
};

// The report a previous life of scada-tagd left in its two tags (decision
// D-369): read before the mark of a reused region, written again once the
// new life is RUNNING.
struct LastReport {
    std::uint64_t config_id = 0;
    std::int64_t config_state = 0;
};

// The report in the records `id_slot` and `state_slot` of the `tags`
// region `tags`: both GOOD, the id set and not 0. Nothing otherwise: a
// previous life that never reported, or whose report cannot be read.
std::optional<LastReport> last_report_in(std::span<std::byte> tags,
                                         std::uint32_t id_slot,
                                         std::uint32_t state_slot) noexcept {
    const auto record = [tags](std::uint32_t slot) -> TagRecord& {
        return shared_at<TagRecord>(
            tags,
            sizeof(RegionHeader) + (std::size_t{slot} * sizeof(TagRecord)));
    };
    RecordCopy id_copy;
    RecordCopy state_copy;
    if (!read_record(record(id_slot), id_copy) ||
        !read_record(record(state_slot), state_copy)) {
        return std::nullopt;
    }
    const auto good = [](const RecordCopy& copy) {
        return copy.quality == to_raw(Quality::GOOD) &&
               (copy.quality_flags & to_raw(QualityFlag::NOT_INIT)) == 0;
    };
    if (!good(id_copy) || !good(state_copy) || id_copy.value == 0) {
        return std::nullopt;
    }
    return LastReport{
        .config_id = id_copy.value,
        .config_state = std::bit_cast<std::int64_t>(state_copy.value)};
}

// The names of those tags.
constexpr std::string_view CONFIG_ID_TAG = "sys.proc.tagd.config_id";
constexpr std::string_view CONFIG_STATE_TAG = "sys.proc.tagd.config_state";
// The regions of other processes scada-tagd cannot map (12.5, D-271).
constexpr std::string_view REGIONS_REFUSED_TAG =
    "sys.proc.tagd.regions_refused";
// The processes attached to a generation of another layout version (12.5;
// D-300, D-304).
constexpr std::string_view FOREIGN_LAYOUT_PROCESSES_TAG =
    "sys.proc.tagd.foreign_layout_processes";
// Per process, whether the retained values of its owners reach the disk
// (12.5, tag database 12; D-402): `<prefix><process>.failing` and
// `<prefix><process>.write_failures`.
constexpr std::string_view RETAIN_HEALTH_PREFIX = "sys.proc.tagd.retain.";

// Everything a GenerationHost holds. The public class forwards to it.
class GenerationHost::Impl {
public:
    // `GenerationHost::start`.
    [[nodiscard]] static Result<std::unique_ptr<Impl>> start(
        const TagSet& tag_set, const HostOptions& options, std::string& detail,
        HostStartFailure& failure);

    // `GenerationHost::change` up to its commit: the host of the new
    // generation, which then holds the retain keeper and watches this
    // generation as retired. On an error this host is unchanged and nothing
    // of the new generation stays.
    [[nodiscard]] Result<std::unique_ptr<Impl>> change(const TagSet& tag_set,
                                                       std::string& detail);

    // The rest of `change` once `current` names the new generation, `next`:
    // the old one set RETIRING, the retain keeper handed to `next`. Nothing
    // here may fail (D-228, D-262).
    // `retired_at` is the stamp of the start of the change (D-279, D2).
    void finish_change(Impl& next, std::uint64_t generation,
                       const std::string& name, const ConfigHash& hash,
                       const RetainStamp& retired_at) noexcept;

    // Keeps the watch of the retired generation `generation` to try again
    // at the next check; counts it.
    void keep_retired_watch(std::uint64_t generation, std::int64_t now,
                            const RetainStamp& retired_at) noexcept;

    // The counts of retain watches that failed for want of memory, into
    // `report` (D-262).
    void note_watch_failures(CheckReport& report) const noexcept {
        report.retain_watch_failures = watch_failures_;
        report.retain_watch_failures_lost = watch_failures_lost_;
    }

    // Makes the retain watches a change could not make for want of memory
    // (#331, D-262). It may run out of memory again: each is cleared only
    // once made, so the next check tries it again.
    void retry_watches();

    // Leaves this generation after a change: `proc.tagd` stops being
    // RUNNING, so that its owner counts as gone (section 11.3, step 3).
    void leave() noexcept { proc_.set_state(ProcessState::STOPPING); }

    [[nodiscard]] std::uint64_t generation() const noexcept {
        return open_.generation;
    }
    [[nodiscard]] bool reused() const noexcept { return reused_; }
    [[nodiscard]] const std::vector<std::string>& notes() const noexcept {
        return notes_;
    }
    [[nodiscard]] std::uint32_t heartbeat_check_ms() const noexcept {
        return heartbeat_check_ms_;
    }
    [[nodiscard]] const ClockWait& clock_wait() const noexcept {
        return clock_wait_;
    }
    [[nodiscard]] std::uint32_t heartbeat_timeout_ms() const noexcept {
        return heartbeat_timeout_ms_;
    }

    void heartbeat(std::int64_t now_mono_ns) noexcept {
        proc_.heartbeat(now_mono_ns);
    }
    [[nodiscard]] CheckReport check(std::int64_t now_mono_ns);
    [[nodiscard]] CheckReport flush_retained();
    [[nodiscard]] CheckReport wait_retained_written() {
        CheckReport report;
        keeper_->wait_written(report);
        return report;
    }
    [[nodiscard]] std::optional<bool> is_down(
        std::string_view process) const noexcept;
    void stop() noexcept { proc_.set_state(ProcessState::STOPPING); }
    [[nodiscard]] Status set_config(std::uint64_t config_id,
                                    std::int64_t state) noexcept;
    void set_check_period(std::int64_t period_ns) noexcept {
        keeper_->set_check_period(period_ns);
    }

private:
    // Opens and locks the base directory and reads `current`.
    [[nodiscard]] Result<std::optional<std::uint64_t>> open_base(
        const HostOptions& options, std::string& detail);

    // Reuses the generation `current`, if there is one and it can be
    // reused, or builds the next one (section 11.1, steps 2 and 3).
    [[nodiscard]] Status open_generation(const TagSet& tag_set,
                                         const ResolvedTagSet& resolved,
                                         std::optional<std::uint64_t> current,
                                         std::string& detail);

    // Fills `peers_` and `expected_` from the tag set. `image` is the
    // header of the generation.
    void describe(const TagSet& tag_set, const ResolvedTagSet& resolved,
                  std::span<const std::byte> image);

    // Contract 1.2, section 3.4 (decision D-171): at the first start in a
    // boot with the clock not synchronised, waits at most
    // `options.clock_wait_ms` for it; `generation_found`: the base
    // directory holds a generation, so this is no first start.
    void wait_for_clock(const HostOptions& options, bool generation_found);

    // Attaches `proc.tagd`. `go_running` then sets it RUNNING and writes
    // the first heartbeat, once the own owner is attached (decision
    // D-369: its records are marked before RUNNING).
    [[nodiscard]] Status attach_own_region(std::string& detail);
    // Sets `proc.tagd` RUNNING and writes the first heartbeat; then, in a
    // reused generation, writes the report the previous life left again,
    // as the first writes of this life (decision D-369).
    void go_running();

    // Attaches the regions of the owner `tagd` (configuration schemas 12.3,
    // decision D-162) as any process attaches its owners, and finds its
    // two tags `sys.proc.tagd.config_id` and `config_state` (decision
    // D-232). A tag set whose `tagd` has no owner, or whose owner lacks
    // those two tags, leaves `config_` empty: `set_config` then writes
    // nothing.
    [[nodiscard]] Status attach_own_owner(std::string& detail);

    // Writes `bits` to the record of `slot` of the own owner and appends
    // its change, if it changed (sections 6.1, 8.1). Const because the
    // records live in the mapped regions, not in this object.
    void write_own(const OwnTag& tag, std::uint64_t bits, std::int64_t time_ns,
                   std::int64_t mono_ns) const noexcept;
    // The record of `tag` in the own owner's `tags` region.
    [[nodiscard]] TagRecord& own_record(const OwnTag& tag) const noexcept;

    // Watches the current generation and every other generation in the
    // base directory for retained values and removal (decision D-45); sets
    // a generation that is not current and not yet RETIRING to RETIRING.
    [[nodiscard]] Status watch_generations(std::string& detail);

    // The user that must own `entry`, or nothing if the header does not
    // list it.
    [[nodiscard]] std::optional<std::uint32_t> owner_of(
        std::string_view entry) const;

    // Removes what does not belong in the generation directory.
    void sweep(CheckReport& report);

    // Adds to `report` the late heartbeats `peer` counted since the
    // previous check (section 10.1). The first sample of a mapping is a
    // baseline: reported only if it is not 0, and marked as such.
    void note_late_beats(Peer& peer, CheckReport& report) const;

    // Adds to `report` the lives `peer` started since the previous sample
    // (section 10.1), if it is up at this check. `came_up` says that this
    // check found it up after it was down. The first sample of a mapping is
    // a baseline and is not reported.
    static void note_starts(Peer& peer, bool is_up, bool came_up,
                            CheckReport& report);
    // The regions of other processes this check and the keeper's could not
    // map, into `report.regions_refused` and, when it changed, into
    // `sys.proc.tagd.regions_refused` (D-271).
    void note_regions_refused(CheckReport& report);
    // Writes `sys.proc.tagd.retain.<process>.*` from the keeper's health of
    // the process's owners, on change and at the first check (D-402).
    void note_retain_health();
    // The processes attached to a generation of another layout version,
    // into `report.foreign_attached` (#234, D-300) and, after a complete
    // look that changed the count, into
    // `sys.proc.tagd.foreign_layout_processes` (D-304). Reads only the
    // first 12 bytes of each such header and probes its `proc` locks.
    void note_foreign_attached(CheckReport& report);
    // Adds to `report` what is attached to the generation `number`, whose
    // directory is `entry`, if it is of another layout version. False if
    // it could not be looked at; what the last look found then stands.
    bool look_at_foreign(const std::string& entry, std::uint64_t number,
                         CheckReport& report);
    // Adds to `report` what the previous check found attached to
    // `generation`, as not first seen.
    void keep_foreign_last(std::uint64_t generation, CheckReport& report) const;
    // Applies the range rule of section 9.2 to `queue` and adds to
    // `report` a change of its state. Called after every `proc` region was
    // observed in this check.
    void judge_queue(WatchedQueue& queue, CheckReport& report);

    [[nodiscard]] std::uint32_t& down_flag(const Peer& peer) const noexcept {
        return shared_at<ProcessEntry>(open_.header.bytes(), peer.entry_offset)
            .down;
    }

    Fd base_;  // holds the lock of this instance
    OpenGeneration open_;
    OwnProcRegion proc_;
    // The regions of the owner `tagd` and its two tags (D-232); written
    // from the thread that calls `set_config` only.
    OwnedOwner own_owner_;
    std::uint32_t own_ring_capacity_ = 0;
    std::optional<OwnConfigTags> config_;
    // Decision D-369: the report of the previous life, if it left one.
    std::optional<LastReport> last_report_;
    // `sys.proc.tagd.regions_refused` and
    // `sys.proc.tagd.foreign_layout_processes`, if the tag set gives them,
    // and the value each last had (D-271, D-304). Written by `check`, which
    // runs on the thread of `set_config`.
    std::optional<OwnTag> regions_refused_tag_;
    std::optional<OwnTag> foreign_tag_;
    // `sys.proc.tagd.retain.<process>.*` of each process whose two tags the
    // tag set gives (D-402), with its owners and what was last written.
    // Written by `check`, after the keeper's look.
    struct RetainHealthTags {
        std::vector<std::string> owners;
        OwnTag failing;
        OwnTag write_failures;
        bool written = false;
        bool failing_value = false;
        std::uint64_t failures_value = 0;
    };
    std::vector<RetainHealthTags> retain_health_;
    std::uint64_t regions_refused_ = 0;
    std::uint64_t foreign_written_value_ = 0;
    bool regions_refused_written_ = false;
    bool foreign_written_ = false;
    // What the previous check found attached to a generation of another
    // layout version (D-300), kept by a check that cannot look at a
    // generation (D-304).
    std::vector<ForeignAttached> foreign_last_;
    // The generations whose header was found with another layout version,
    // and that version: a version never changes, so a header that cannot
    // be read for a moment does not make such a generation look like one
    // of this version (D-304). Forgotten once its directory is gone.
    std::map<std::uint64_t, std::uint32_t> foreign_layouts_;
    // HostOptions::after_config_write.
    std::function<void(std::uint32_t)> after_config_write_;
    bool reused_ = false;
    bool checked_ = false;  // `check` ran at least once
    std::vector<std::string> notes_;
    std::uint32_t heartbeat_check_ms_ = 0;
    std::uint32_t heartbeat_timeout_ms_ = 0;
    std::uint32_t tagd_uid_ = 0;
    std::vector<Peer> peers_;           // in process index order
    std::vector<WatchedQueue> queues_;  // in queue id order
    ExpectedEntries expected_;
    // Entries that could not be removed and were reported.
    std::set<std::string, std::less<>> stuck_;
    std::unique_ptr<RetainKeeper> keeper_;
    // Retain watches that a generation change could not make for want of
    // memory, tried again at each check (#331, D-262). Fixed size, so
    // that recording one allocates nothing.
    struct RetiredWatch {
        std::uint64_t generation = 0;
        std::int64_t retired_mono_ns = 0;
        RetainStamp retired_at;
        bool pending = false;
    };
    static constexpr std::size_t RETIRED_WATCH_SLOTS = 4;
    bool rewatch_current_ = false;
    bool reload_ = false;
    std::array<RetiredWatch, RETIRED_WATCH_SLOTS> rewatch_retired_{};
    // Watches that failed for want of memory since start, and those whose
    // retry could not be kept (every slot taken): counted, never allocated.
    std::uint64_t watch_failures_ = 0;
    std::uint64_t watch_failures_lost_ = 0;
    // What `start` did to retained values, reported by the first check.
    CheckReport start_report_;
    // The file system calls and clocks of the retain writer; borrowed.
    RetainFileOps* ops_ = nullptr;
    ClockWait clock_wait_;
};

void GenerationHost::Impl::describe(const TagSet& tag_set,
                                    const ResolvedTagSet& resolved,
                                    std::span<const std::byte> image) {
    expected_.emplace(HEADER_REGION_NAME, tagd_uid_);
    for (std::size_t i = 0; i < resolved.processes.size(); ++i) {
        const ProcessDefinition& process =
            tag_set.processes.at(resolved.processes[i]);
        Peer peer;
        peer.region.process = process.name;
        // Below MAX_PROCESSES, which fits 16 bits.
        peer.region.process_index = static_cast<std::uint16_t>(i);
        peer.region.generation = open_.generation;
        peer.region.queue_count = resolved.queues.size();
        peer.region.uid = process.uid;
        peer.heartbeat_timeout_ms = process.heartbeat_timeout_ms;
        peer.entry_offset = process_entry_offset(image, i);
        peer.self = process.name == TAGD_PROCESS_NAME;
        expected_.emplace(proc_region_name(process.name), process.uid);
        peers_.push_back(std::move(peer));
    }
    for (const ResolvedOwner& owner : resolved.owners) {
        const std::string& name = tag_set.owners.at(owner.definition).name;
        const std::uint32_t uid = peers_.at(owner.process_index).region.uid;
        expected_.emplace("tags." + name, uid);
        expected_.emplace("changes." + name, uid);
        if (owner.string_slots != 0) {
            expected_.emplace("strings." + name, uid);
        }
    }
    for (std::size_t i = 0; i < resolved.queues.size(); ++i) {
        const ResolvedQueue& queue = resolved.queues[i];
        const QueueDefinition& definition = tag_set.queues.at(queue.definition);
        // The region of a queue is written by its producer.
        const std::uint32_t uid = peers_.at(queue.producer_process).region.uid;
        expected_.emplace(definition.name, uid);
        WatchedQueue watched;
        watched.name = definition.name;
        watched.capacity = definition.capacity;
        watched.queue_id = i;
        watched.consumer_process = queue.consumer_process;
        watched.producer_process = queue.producer_process;
        watched.report_missing =
            queue.kind == QueueKind::EVENTS || queue.kind == QueueKind::CMD;
        watched.identity.kind = queue_region_kind(queue.kind);
        watched.identity.generation = open_.generation;
        watched.identity.size_bytes = queue_region_size(
            definition.capacity, queue_record_size(queue.kind));
        // As the library maps it (PeerRegions): the owner index of a queue
        // region is its producer's process index. Below MAX_QUEUES, which
        // fits 16 bits.
        watched.identity.owner_index = queue.producer_process;
        watched.identity.queue_id = static_cast<std::uint16_t>(i);
        watched.identity.uid = uid;
        queues_.push_back(std::move(watched));
    }
}

std::optional<std::uint32_t> GenerationHost::Impl::owner_of(
    std::string_view entry) const {
    if (const auto listed = expected_.find(entry); listed != expected_.end()) {
        return listed->second;
    }
    // A region being created (section 3.2) has the owner of the region.
    const std::string_view region = region_of_temporary(entry);
    if (const auto listed = expected_.find(region);
        listed != expected_.end() && is_temporary_name_of(entry, region)) {
        return listed->second;
    }
    return std::nullopt;
}

void GenerationHost::Impl::sweep(CheckReport& report) {
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(open_.directory.get(), ignored);
    if (!entries.ok()) {
        return;  // tried again at the next check
    }
    for (const std::string& entry : entries.value()) {
        const std::optional<std::uint32_t> owner = owner_of(entry);
        if (owner.has_value()) {
            struct stat info {};
            if (::fstatat(open_.directory.get(), entry.c_str(), &info,
                          AT_SYMLINK_NOFOLLOW) != 0 ||
                info.st_uid == *owner) {
                continue;  // gone meanwhile, or rightly there
            }
        }
        bool removed = ::unlinkat(open_.directory.get(), entry.c_str(), 0) == 0;
        if (!removed && errno == EISDIR) {
            removed = ::unlinkat(open_.directory.get(), entry.c_str(),
                                 AT_REMOVEDIR) == 0;
        }
        if (removed) {
            stuck_.erase(entry);
            report.swept.push_back(SweptEntry{entry, true});
        } else if (errno != ENOENT && stuck_.insert(entry).second) {
            report.swept.push_back(SweptEntry{entry, false});
        }
    }
}

Result<std::optional<std::uint64_t>> GenerationHost::Impl::open_base(
    const HostOptions& options, std::string& detail) {
    Result<Fd> base =
        open_base_directory(options.base_dir, options.tagd_uid, detail);
    if (!base.ok()) {
        return base.status();
    }
    base_ = std::move(base).value();
    if (::flock(base_.get(), LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        detail = "cannot lock the base directory: " + errno_text(error);
        return error == EWOULDBLOCK
                   ? Status(StatusCode::ALREADY_EXISTS,
                            "another scada-tagd uses the base directory")
                   : Status(StatusCode::IO_ERROR,
                            "cannot lock the base directory");
    }
    return read_current(base_.get(), notes_, detail);
}

Status GenerationHost::Impl::open_generation(
    const TagSet& tag_set, const ResolvedTagSet& resolved,
    std::optional<std::uint64_t> current, std::string& detail) {
    // The header this tag set builds, for the generation `current` points
    // to if there is one. Its size and hash do not depend on the generation.
    const Result<HeaderImage> image = build_header(
        tag_set, {.generation = current.value_or(0), .created_time_ns = 0},
        detail);
    if (!image.ok()) {
        return image.status();
    }
    std::optional<OpenGeneration> open;
    if (current.has_value()) {
        open = try_reuse(base_.get(), *current, image.value(),
                         resolved.processes.size(), tagd_uid_, notes_);
    }
    reused_ = open.has_value();
    if (open.has_value()) {
        open_ = std::move(*open);
        describe(tag_set, resolved, open_.header.bytes());
        return {};
    }

    const auto finish = [this](std::uint64_t generation) {
        keeper_->finish_now(base_.get(), generation, monotonic_ns(),
                            start_report_);
    };
    const Result<std::uint64_t> highest =
        clean_base_directory(base_.get(), current, finish, notes_, detail);
    if (!highest.ok()) {
        return highest.status();
    }
    if (highest.value() == std::numeric_limits<std::uint64_t>::max()) {
        detail = "the generation numbers are used up";
        return {StatusCode::OUT_OF_RANGE, "no generation number is left"};
    }
    // Before anything is published: a generation whose processes then
    // cannot create their regions is worse than none.
    const Status room = check_room(
        base_.get(),
        total_region_bytes(tag_set, resolved, image.value().bytes.size()),
        detail);
    if (!room.ok()) {
        return room;
    }
    // Described, and the header to retire mapped, before anything is
    // created: the offsets of the process entries do not depend on the
    // generation number. Running out of memory here leaves nothing new on
    // disk; after the switch below nothing may fail (#331, D-262).
    const std::uint64_t generation = highest.value() + 1;
    open_.generation = generation;
    describe(tag_set, resolved, image.value().bytes);
    std::optional<RetireTarget> old;
    if (current.has_value()) {
        old = prepare_retire(base_.get(), *current, tagd_uid_);
    }
    Result<OpenGeneration> created =
        create_generation(base_.get(), generation, tag_set, resolved, tagd_uid_,
                          detail, /*switch_now=*/true);
    if (!created.ok()) {
        return created.status();
    }
    open_ = std::move(created).value();
    keeper_->note_created(generation);
    if (old.has_value()) {
        retire(*old, notes_);
    }
    return {};
}

void GenerationHost::Impl::wait_for_clock(const HostOptions& options,
                                          bool generation_found) {
    if (options.clock_wait_ms == 0 || !keeper_->persists() ||
        generation_found) {
        return;
    }
    RetainClockSample clock = ops_->clock_now();
    // A start after the first in this boot does not wait: the clock it
    // found then is the one the processes restore with.
    if (clock.clock_synced || keeper_->alive_file_of_boot(clock.boot_id)) {
        return;
    }
    clock_wait_.waited = true;
    // Bounded by a deadline on CLOCK_MONOTONIC, not by the pauses asked
    // for: a pause that ends early (a signal, or a sigtimedwait that fails
    // at once) must not end the wait early (review of PR 209). Such a pause
    // makes the loop look at the clock more often, never longer than the
    // bound.
    const std::int64_t total =
        std::int64_t{std::min(options.clock_wait_ms, MAX_CLOCK_WAIT_MS)} *
        NANOSECONDS_PER_MS;
    const std::int64_t began = ops_->now_mono_ns();
    const std::int64_t deadline = began + total;
    std::int64_t now = began;
    while (!clock.clock_synced && now < deadline) {
        const std::int64_t pause = std::min(deadline - now, CLOCK_WAIT_POLL_NS);
        const bool stop = options.clock_wait_pause
                              ? options.clock_wait_pause(pause)
                              : sleep_for(pause);
        now = ops_->now_mono_ns();
        if (stop) {
            clock_wait_.stopped = true;
            break;
        }
        clock = ops_->clock_now();
    }
    clock_wait_.synced = clock.clock_synced;
    clock_wait_.waited_ms =
        std::clamp<std::int64_t>(now - began, 0, total) / NANOSECONDS_PER_MS;
}

Status GenerationHost::Impl::attach_own_region(std::string& detail) {
    const auto own = std::ranges::find_if(
        peers_, [](const Peer& peer) { return peer.self; });
    if (own == peers_.end()) {
        // `start` checked that the tag set holds the process.
        return {StatusCode::INTERNAL, "the process of scada-tagd is missing"};
    }
    Result<OwnProcRegion> proc =
        OwnProcRegion::attach(open_.directory.get(), own->region, detail);
    if (!proc.ok()) {
        return proc.status();
    }
    proc_ = std::move(proc).value();
    proc_.count_late_after(own->heartbeat_timeout_ms);
    return {};
}

void GenerationHost::Impl::go_running() {
    // Counted like the lives of other processes (section 10.1), for the
    // readers of `proc.tagd`; scada-tagd does not watch its own count.
    proc_.count_start();
    proc_.set_state(ProcessState::RUNNING);
    proc_.first_heartbeat(monotonic_ns());
    if (last_report_.has_value()) {
        // The marked tags read NOT_INIT, so set_config writes the state,
        // then the id, the protocol of D-232 for an id never set.
        static_cast<void>(
            set_config(last_report_->config_id, last_report_->config_state));
        last_report_.reset();
    }
}

Status GenerationHost::Impl::attach_own_owner(std::string& detail) {
    const std::span<std::byte> header = open_.header.bytes();
    const Result<HeaderContents> contents =
        read_header(header, open_.generation, detail);
    if (!contents.ok()) {
        return contents.status();
    }
    const std::vector<ProcessInfo>& processes = contents.value().processes;
    const auto process = std::ranges::find_if(
        processes,
        [](const ProcessInfo& info) { return info.name == TAGD_PROCESS_NAME; });
    const std::vector<OwnerInfo>& owners = contents.value().owners;
    const auto owner = std::ranges::find_if(
        owners, [&processes, &process](const OwnerInfo& info) {
            return process != processes.end() &&
                   info.name == TAGD_PROCESS_NAME &&
                   info.process_index == process - processes.begin();
        });
    if (owner == owners.end()) {
        return {};  // a tag set without the owner (before D-162): no tags
    }
    const std::size_t owner_index =
        static_cast<std::size_t>(owner - owners.begin());
    std::vector<TagType> types;
    types.reserve(owner->tag_count);
    for (std::uint32_t slot = 0; slot < owner->tag_count; ++slot) {
        const std::optional<TagType> type =
            slot_type(header, contents.value(), owner_index, slot);
        if (!type.has_value()) {
            detail = "the slot table of owner tagd is not valid";
            return {StatusCode::DATA_CORRUPT, "the header is not valid"};
        }
        types.push_back(*type);
    }
    OwnerRegionsSpec spec;
    spec.generation = open_.generation;
    spec.owner_index = owner_index;
    spec.name = owner->name;
    spec.uid = owner->uid;
    spec.tag_count = owner->tag_count;
    spec.string_slots = owner->string_slots;
    spec.ring_capacity = owner->change_ring_capacity;
    spec.types = types;
    // `sys.proc.*` tags are never retained (configuration schemas 12.5):
    // nothing to restore, and every tag of a reused region is marked
    // (decision D-369). Before the mark, the report the previous life left
    // is kept, to be written again once this life is RUNNING.
    const std::optional<TagEntry> id_entry =
        find_tag(header, contents.value(), CONFIG_ID_TAG);
    const std::optional<TagEntry> state_entry =
        find_tag(header, contents.value(), CONFIG_STATE_TAG);
    if (id_entry.has_value() && state_entry.has_value() &&
        id_entry->owner_index == owner_index &&
        state_entry->owner_index == owner_index &&
        id_entry->type == TagType::UINT64 &&
        state_entry->type == TagType::INT64) {
        spec.before_mark = [this, id_slot = id_entry->slot,
                            state_slot =
                                state_entry->slot](std::span<std::byte> tags) {
            last_report_ = last_report_in(tags, id_slot, state_slot);
        };
    }
    spec.mark_real_ns = realtime_ns();
    spec.mark_mono_ns = monotonic_ns();
    std::uint32_t repaired = 0;
    Result<OwnedOwner> owned =
        attach_owner_regions(open_.directory.get(), spec, repaired, detail);
    if (!owned.ok()) {
        return owned.status();
    }
    own_owner_ = std::move(owned).value();
    own_ring_capacity_ = owner->change_ring_capacity;
    // Only a tag of this owner, of the type 12.5 gives it, is written: the
    // API cannot reach a tag of another owner (tag database section 6).
    const auto own_tag = [&](std::string_view name,
                             TagType type) -> std::optional<OwnTag> {
        const std::optional<TagEntry> entry =
            find_tag(header, contents.value(), name);
        if (!entry.has_value() || entry->owner_index != owner_index ||
            entry->type != type) {
            return std::nullopt;
        }
        return OwnTag{
            .handle = entry->handle, .slot = entry->slot, .type = type};
    };
    const std::optional<OwnTag> id_tag =
        own_tag(CONFIG_ID_TAG, TagType::UINT64);
    const std::optional<OwnTag> state_tag =
        own_tag(CONFIG_STATE_TAG, TagType::INT64);
    if (id_tag.has_value() && state_tag.has_value()) {
        config_ =
            OwnConfigTags{.config_id = *id_tag, .config_state = *state_tag};
    }
    regions_refused_tag_ = own_tag(REGIONS_REFUSED_TAG, TagType::UINT64);
    foreign_tag_ = own_tag(FOREIGN_LAYOUT_PROCESSES_TAG, TagType::UINT64);
    for (std::size_t index = 0; index < processes.size(); ++index) {
        const std::string base =
            std::string(RETAIN_HEALTH_PREFIX) + processes[index].name;
        const std::optional<OwnTag> failing =
            own_tag(base + ".failing", TagType::BOOL);
        const std::optional<OwnTag> failures =
            own_tag(base + ".write_failures", TagType::UINT64);
        if (!failing.has_value() || !failures.has_value()) {
            continue;  // a tag set from before D-402: nothing written
        }
        RetainHealthTags tags{.owners = {},
                              .failing = *failing,
                              .write_failures = *failures,
                              .written = false,
                              .failing_value = false,
                              .failures_value = 0};
        for (const OwnerInfo& each : owners) {
            if (each.process_index == index) {
                tags.owners.push_back(each.name);
            }
        }
        retain_health_.push_back(std::move(tags));
    }
    return {};
}

void GenerationHost::Impl::write_own(const OwnTag& tag, std::uint64_t bits,
                                     std::int64_t time_ns,
                                     std::int64_t mono_ns) const noexcept {
    // GOOD with no device time: as a process writes such a value (section
    // 6), by the same rule, `update_of`.
    const RecordUpdate update =
        update_of(to_raw(Quality::GOOD), 0, bits, 0, time_ns, mono_ns);
    // Section 6.1: the change entry follows the write, and only a change
    // has one.
    if (!write_record(own_record(tag), update)) {
        return;
    }
    ChangeEntry entry;
    entry.update_mono_ns = update.update_mono_ns;
    entry.handle = tag.handle;
    entry.type = to_raw(tag.type);
    entry.quality = update.quality;
    entry.quality_flags = update.quality_flags;
    entry.value = update.value;
    entry.source_time_ns = update.source_time_ns;
    append_change(own_owner_.changes.memory.bytes(), own_ring_capacity_, entry);
}

TagRecord& GenerationHost::Impl::own_record(const OwnTag& tag) const noexcept {
    return shared_at<TagRecord>(
        own_owner_.tags.memory.bytes(),
        sizeof(RegionHeader) + (std::size_t{tag.slot} * sizeof(TagRecord)));
}

Status GenerationHost::Impl::set_config(std::uint64_t config_id,
                                        std::int64_t state) noexcept {
    if (!config_.has_value()) {
        return {StatusCode::NOT_FOUND,
                "the tag set gives scada-tagd no config_id and config_state"};
    }
    if (config_id == 0) {
        return {StatusCode::INVALID_ARGUMENT,
                "config_id 0 means no report; it is never reported"};
    }
    // The protocol of #289 (decision D-232). A reader reads the id, the
    // state, then the id again, and takes the pair only if both ids are the
    // same non-zero value with the same change count. So an id that moves
    // goes through 0 first: 0, then the new state, then the new id. Each
    // record is published with release after the one before (6.1), so a
    // reader that sees the new id twice sees the state written before it,
    // and one that sees the old id twice read no state of the new one. A
    // change of the state alone writes the state alone. An id never read as
    // a value (NOT_INIT) needs no 0.
    // A record that cannot be read counts as one that may hold any id.
    RecordCopy current;
    const bool read = read_record(own_record(config_->config_id), current);
    const bool never_set =
        read && (current.quality_flags & to_raw(QualityFlag::NOT_INIT)) != 0;
    const bool same_id = read && !never_set &&
                         current.quality == to_raw(Quality::GOOD) &&
                         current.value == config_id;
    const bool through_zero = !never_set && !same_id;
    // One instant for the whole report.
    const std::int64_t time_ns = realtime_ns();
    const std::int64_t mono_ns = monotonic_ns();
    std::uint32_t step = 0;
    const auto after_write = [&] {
        ++step;
        if (after_config_write_) {
            after_config_write_(step);
        }
    };
    if (through_zero) {
        write_own(config_->config_id, 0, time_ns, mono_ns);
        after_write();
    }
    write_own(config_->config_state, std::bit_cast<std::uint64_t>(state),
              time_ns, mono_ns);
    after_write();
    if (!same_id) {
        write_own(config_->config_id, config_id, time_ns, mono_ns);
        after_write();
    }
    return {};
}

Result<std::unique_ptr<GenerationHost::Impl>> GenerationHost::Impl::start(
    const TagSet& tag_set, const HostOptions& options, std::string& detail,
    HostStartFailure& failure) {
    const ProcessDefinition* self = nullptr;
    const Result<ResolvedTagSet> resolved =
        checked_tag_set(tag_set, options.tagd_uid, self, detail);
    if (!resolved.ok()) {
        return resolved.status();
    }

    auto impl = std::make_unique<Impl>();
    impl->tagd_uid_ = options.tagd_uid;
    impl->heartbeat_check_ms_ = tag_set.heartbeat_check_ms;
    impl->heartbeat_timeout_ms_ = self->heartbeat_timeout_ms;

    const Result<std::optional<std::uint64_t>> current =
        impl->open_base(options, detail);
    if (!current.ok()) {
        return current.status();
    }
    const Result<ConfigHash> hash = config_hash(tag_set, detail);
    if (!hash.ok()) {
        return hash.status();
    }
    impl->ops_ = options.retain_file_ops != nullptr ? options.retain_file_ops
                                                    : &system_retain_file_ops();
    Result<std::unique_ptr<RetainKeeper>> keeper = RetainKeeper::open(
        options.retain_dir, options.tagd_uid, impl->base_.get(),
        options.retain_interval_ms, hash.value(), detail, *impl->ops_,
        options.alive_period_ns > 0 ? options.alive_period_ns
                                    : ALIVE_PERIOD_NS);
    if (!keeper.ok()) {
        failure = HostStartFailure::RETAIN_DIRECTORY;
        return keeper.status();
    }
    impl->keeper_ = std::move(keeper).value();
    impl->after_config_write_ = options.after_config_write;
    impl->wait_for_clock(options, current.value().has_value());
    if (impl->clock_wait_.stopped) {
        failure = HostStartFailure::STOPPED;
        detail = "asked to stop while waiting for the clock";
        return Status(StatusCode::UNAVAILABLE, "stopped before it started");
    }
    // Until scada-tagd says its loop period, the check interval of the set
    // bounds it (decision D-62).
    impl->keeper_->set_check_period(std::int64_t{tag_set.heartbeat_check_ms} *
                                    NANOSECONDS_PER_MS);
    // Decision D-279, D2: before the start creates a generation, so that no
    // write in it can come before this stamp, which values read from the
    // generation it retires take.
    impl->keeper_->note_start(impl->keeper_->stamp_now());
    if (const Status opened = impl->open_generation(tag_set, resolved.value(),
                                                    current.value(), detail);
        !opened.ok()) {
        return opened;
    }
    if (impl->reused_) {
        // A file under the name `proc.tagd` that another user created would
        // stop the attach below; scada-tagd is the one that removes it.
        CheckReport ignored;
        impl->sweep(ignored);
    }
    if (const Status attached = impl->attach_own_region(detail);
        !attached.ok()) {
        return attached;
    }
    if (const Status owned = impl->attach_own_owner(detail); !owned.ok()) {
        return owned;
    }
    impl->go_running();
    if (const Status watched = impl->watch_generations(detail); !watched.ok()) {
        return watched;
    }
    return impl;
}

Result<std::unique_ptr<GenerationHost::Impl>> GenerationHost::Impl::change(
    const TagSet& tag_set, std::string& detail) {
    // Decision D-279, D2: before the new generation exists, so that no
    // write in it can come before this stamp, which values read from the
    // generation this change retires take.
    const RetainStamp retired_at = keeper_->stamp_now();
    const ProcessDefinition* self = nullptr;
    const Result<ResolvedTagSet> resolved =
        checked_tag_set(tag_set, tagd_uid_, self, detail);
    if (!resolved.ok()) {
        return resolved.status();
    }
    const Result<ConfigHash> hash = config_hash(tag_set, detail);
    if (!hash.ok()) {
        return hash.status();
    }
    const Result<HeaderImage> image =
        build_header(tag_set, {.generation = 0, .created_time_ns = 0}, detail);
    if (!image.ok()) {
        return image.status();
    }
    // Past every directory there, a retired one still being finished
    // included: a number is never used twice in a boot (section 11.3).
    const Result<std::uint64_t> highest =
        highest_generation(base_.get(), open_.generation, detail);
    if (!highest.ok()) {
        return highest.status();
    }
    if (highest.value() == std::numeric_limits<std::uint64_t>::max()) {
        detail = "the generation numbers are used up";
        return Status(StatusCode::OUT_OF_RANGE, "no generation number is left");
    }
    // Room for the new generation beside the ones there: their regions stay
    // until their processes leave (contract 3.4).
    if (const Status room =
            check_room(base_.get(),
                       total_region_bytes(tag_set, resolved.value(),
                                          image.value().bytes.size()),
                       detail);
        !room.ok()) {
        return room;
    }

    auto next = std::make_unique<Impl>();
    // The same lock: a duplicate shares the open file description the lock
    // is held on, so it is held without a gap (decision D-228).
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    next->base_ = Fd(::fcntl(base_.get(), F_DUPFD_CLOEXEC, 0));
    if (!next->base_.valid()) {
        detail = "cannot duplicate the base directory: " + errno_text(errno);
        return Status(StatusCode::IO_ERROR,
                      "cannot keep the lock of the base directory");
    }
    next->tagd_uid_ = tagd_uid_;
    next->heartbeat_check_ms_ = tag_set.heartbeat_check_ms;
    next->heartbeat_timeout_ms_ = self->heartbeat_timeout_ms;
    next->ops_ = ops_;
    next->after_config_write_ = after_config_write_;
    next->clock_wait_ = clock_wait_;

    const std::uint64_t generation = highest.value() + 1;
    const std::string name = generation_dir_name(generation);
    // Described before anything is created, from the image: the offsets of
    // the process entries do not depend on the generation number. Running
    // out of memory here leaves nothing on disk, and no exception leaves
    // the library.
    next->open_.generation = generation;
    try {
        next->describe(tag_set, resolved.value(), image.value().bytes);
    } catch (const std::bad_alloc&) {
        detail = "out of memory while describing the new generation";
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "cannot describe the new generation");
    }
    // Not current yet: no process can attach before `proc.tagd` is there.
    Result<OpenGeneration> created =
        create_generation(base_.get(), generation, tag_set, resolved.value(),
                          tagd_uid_, detail, /*switch_now=*/false);
    if (!created.ok()) {
        return created.status();
    }
    next->open_ = std::move(created).value();
    // Every step that can fail comes before the switch of `current`, the
    // point of no return; until it, this generation is untouched. Running
    // out of memory here removes it as any other failure does (#331).
    Status prepared;
    try {
        prepared = next->attach_own_region(detail);
        if (prepared.ok()) {
            prepared = next->attach_own_owner(detail);
        }
        if (prepared.ok()) {
            next->go_running();
        }
        if (prepared.ok()) {
            prepared = switch_current(base_.get(), name, detail);
        }
    } catch (const std::bad_alloc&) {
        prepared = Status(StatusCode::RESOURCE_EXHAUSTED,
                          "out of memory while preparing the generation");
    }
    if (!prepared.ok()) {
        next.reset();  // unmaps and releases what it attached
        static_cast<void>(remove_generation(base_.get(), name));
        return prepared;
    }
    finish_change(*next, generation, name, hash.value(), retired_at);
    return next;
}

void GenerationHost::Impl::finish_change(
    Impl& next, std::uint64_t generation, const std::string& name,
    const ConfigHash& hash, const RetainStamp& retired_at) noexcept {
    // RETIRING through this host's own mapping of the old header: nothing
    // after the switch may fail (decisions D-228, D-262). A note that
    // cannot be had for want of memory is dropped; the retained values of
    // a generation that cannot be watched for want of memory are reported
    // as a fault of the file system is, and the change stands.
    const std::uint64_t old = open_.generation;
    HeaderView::set_retiring(open_.header.bytes());
    add_note(next.notes_,
             [&] { return generation_dir_name(old) + " is set to RETIRING"; });
    next.keeper_ = std::move(keeper_);
    next.keeper_->set_config_hash(hash);
    // Retries this host had not made yet pass to the next one.
    next.rewatch_retired_ = rewatch_retired_;
    next.reload_ = reload_;
    next.watch_failures_ = watch_failures_;
    next.watch_failures_lost_ = watch_failures_lost_;
    const auto not_watched = [&](std::string_view why) {
        add_note(next.notes_, [&] {
            return "the retained values of " + name +
                   " are not watched: " + std::string(why);
        });
    };
    // Each step on its own: one that runs out of memory does not skip the
    // others, and is tried again at the next check.
    try {
        std::string detail;
        if (const Status watched = next.keeper_->watch_current(
                next.open_.directory.get(), generation, detail);
            !watched.ok()) {
            // The new header was just built; this is a fault of the file
            // system, reported, and the change stands. The keeper must not
            // go on taking the generation left for the current one; the
            // watch is tried again at the next check (decision D-269).
            next.keeper_->forget_current();
            next.rewatch_current_ = true;
            not_watched(detail);
        }
    } catch (const std::bad_alloc&) {
        next.keeper_->forget_current();
        next.rewatch_current_ = true;
        ++next.watch_failures_;
        not_watched("out of memory");
    }
    const std::int64_t now = monotonic_ns();
    try {
        next.keeper_->watch_retired(base_.get(), old, now, retired_at);
    } catch (const std::bad_alloc&) {
        next.keep_retired_watch(old, now, retired_at);
    }
    try {
        next.keeper_->load();
    } catch (const std::bad_alloc&) {
        next.reload_ = true;
        ++next.watch_failures_;
    }
}

void GenerationHost::Impl::keep_retired_watch(
    std::uint64_t generation, std::int64_t now,
    const RetainStamp& retired_at) noexcept {
    ++watch_failures_;
    for (RetiredWatch& slot : rewatch_retired_) {
        if (!slot.pending) {
            slot = {.generation = generation,
                    .retired_mono_ns = now,
                    .retired_at = retired_at,
                    .pending = true};
            return;
        }
    }
    // Every slot taken: start finishes and removes this generation.
    ++watch_failures_lost_;
}

void GenerationHost::Impl::retry_watches() {
    if (rewatch_current_) {
        std::string detail;
        if (const Status watched = keeper_->watch_current(
                open_.directory.get(), open_.generation, detail);
            !watched.ok()) {
            add_note(notes_, [&] {
                return "the retained values of " +
                       generation_dir_name(open_.generation) +
                       " are not watched: " + detail;
            });
        }
        rewatch_current_ = false;
        reload_ = true;
    }
    for (RetiredWatch& slot : rewatch_retired_) {
        if (slot.pending) {
            keeper_->watch_retired(base_.get(), slot.generation,
                                   slot.retired_mono_ns, slot.retired_at);
            slot.pending = false;
            reload_ = true;
        }
    }
    if (reload_) {
        keeper_->load();
        reload_ = false;
    }
}

Status GenerationHost::Impl::watch_generations(std::string& detail) {
    if (Status current = keeper_->watch_current(open_.directory.get(),
                                                open_.generation, detail);
        !current.ok()) {
        return current;
    }
    const Result<std::vector<std::string>> entries =
        list_directory(base_.get(), detail);
    if (!entries.ok()) {
        return entries.status();
    }
    const std::int64_t now = monotonic_ns();
    for (const std::string& entry : entries.value()) {
        const std::optional<std::uint64_t> generation =
            parse_generation_dir_name(entry);
        if (!generation.has_value() || *generation == open_.generation) {
            continue;
        }
        const std::optional<GenerationState> state = keeper_->watch_retired(
            base_.get(), *generation, now,
            keeper_->start_retired_stamp(base_.get(), *generation));
        if (state.has_value() && state != GenerationState::RETIRING) {
            // Left RUNNING by a scada-tagd that stopped between switching
            // `current` and retiring it.
            RetireTarget target =
                prepare_retire(base_.get(), *generation, tagd_uid_);
            retire(target, notes_);
        }
    }
    keeper_->load();
    return {};
}

CheckReport GenerationHost::Impl::check(std::int64_t now_mono_ns) {
    CheckReport report;
    // Decision D-171: the clocks at the start of the check, so that a stamp
    // is never later than the moment its process was seen alive.
    const RetainClockSample sample = ops_->clock_now();
    std::vector<std::string> alive;
    // A new generation starts with these flags at 1 (D-38): a process that
    // has not attached is no change and needs its own record.
    const bool list_missing = !checked_ && !reused_;
    checked_ = true;
    for (Peer& peer : peers_) {
        const DownReason reason =
            peer.self
                ? DownReason::NONE
                : peer.probe.observe(open_.directory.get(), peer.region,
                                     peer.heartbeat_timeout_ms, now_mono_ns);
        const bool down = reason != DownReason::NONE;
        peer.down = down;
        if (!down) {
            alive.push_back(peer.region.process);
        }
        std::uint32_t& flag = down_flag(peer);
        // Relaxed load: this process is the only writer of the flag.
        const bool changed =
            (load_shared(flag, std::memory_order_relaxed) != 0U) != down;
        if (changed) {
            // Reported before the flag moves: a report that runs out of
            // memory leaves the flag as it was, so that the next check
            // finds the change again (D-262).
            report.changes.push_back(
                ProcessChange{peer.region.process, reason});
            store_shared(flag, down ? 1U : 0U, std::memory_order_release);
        }
        if (!peer.self) {
            note_starts(peer, !down, changed && !down, report);
        }
        if (list_missing && reason == DownReason::REGION_MISSING) {
            report.not_attached.push_back(peer.region.process);
        }
        note_late_beats(peer, report);
    }
    for (WatchedQueue& queue : queues_) {
        judge_queue(queue, report);
    }
    sweep(report);
    retry_watches();
    // Before the keeper, which may remove a retired generation in this
    // check: a process left on one of another layout version is reported
    // at least once before its directory goes (D-300).
    note_foreign_attached(report);
    keeper_->check(base_.get(), now_mono_ns, report, sample, alive);
    note_regions_refused(report);
    note_retain_health();
    if (!start_report_.retain_written.empty() ||
        !start_report_.retain_problems.empty()) {
        report.retain_written.insert(report.retain_written.begin(),
                                     start_report_.retain_written.begin(),
                                     start_report_.retain_written.end());
        report.retain_problems.insert(report.retain_problems.begin(),
                                      start_report_.retain_problems.begin(),
                                      start_report_.retain_problems.end());
        start_report_ = {};
    }
    note_watch_failures(report);
    return report;
}

CheckReport GenerationHost::Impl::flush_retained() {
    CheckReport report;
    // A stop before the first check after a change: the watches that the
    // change could not make are made first, so that the new generation's
    // values are written too (D-262). Still out of memory, what is
    // watched is written.
    try {
        retry_watches();
    } catch (const std::bad_alloc&) {
        report.out_of_memory = true;
    }
    keeper_->flush(report);
    note_watch_failures(report);
    return report;
}

void GenerationHost::Impl::keep_foreign_last(std::uint64_t generation,
                                             CheckReport& report) const {
    for (const ForeignAttached& last : foreign_last_) {
        if (last.generation == generation) {
            ForeignAttached kept = last;
            kept.first_seen = false;
            report.foreign_attached.push_back(std::move(kept));
        }
    }
}

bool GenerationHost::Impl::look_at_foreign(const std::string& entry,
                                           std::uint64_t number,
                                           CheckReport& report) {
    const Fd directory = open_directory_at(base_.get(), entry);
    if (!directory.valid()) {
        // A directory removed since it was listed has nothing attached.
        return errno == ENOENT;
    }
    const std::optional<std::uint32_t> version =
        header_layout_version(directory.get(), tagd_uid_);
    if (version.has_value()) {
        if (*version == LAYOUT_VERSION) {
            foreign_layouts_.erase(number);
            return true;
        }
        foreign_layouts_.insert_or_assign(number, *version);
    }
    // A header not readable now is of another version if it was found so
    // once; one never found so is taken as of this version.
    const auto known = foreign_layouts_.find(number);
    if (known == foreign_layouts_.end()) {
        return true;
    }
    const std::uint32_t layout = known->second;
    std::optional<std::vector<LockedProcess>> locked =
        locked_processes(directory.get());
    if (!locked.has_value()) {
        return false;
    }
    for (LockedProcess& process : *locked) {
        const bool first_seen =
            std::ranges::none_of(foreign_last_, [&](const auto& last) {
                return last.generation == number &&
                       last.process == process.process;
            });
        report.foreign_attached.push_back(
            {.generation = number,
             .layout_version = layout,
             .process = std::move(process.process),
             .first_seen = first_seen,
             .lock_unknown = process.lock_unknown});
    }
    return true;
}

void GenerationHost::Impl::note_foreign_attached(CheckReport& report) {
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(base_.get(), ignored);
    if (!entries.ok()) {
        // Nothing could be looked at: the last look stands, and the tag
        // keeps its value.
        for (ForeignAttached last : foreign_last_) {
            last.first_seen = false;
            report.foreign_attached.push_back(std::move(last));
        }
        return;
    }
    bool complete = true;
    std::set<std::uint64_t> present;
    for (const std::string& entry : entries.value()) {
        const std::optional<std::uint64_t> generation =
            parse_generation_dir_name(entry);
        if (!generation.has_value() || *generation == open_.generation) {
            continue;
        }
        present.insert(*generation);
        if (!look_at_foreign(entry, *generation, report)) {
            complete = false;
            keep_foreign_last(*generation, report);
        }
    }
    std::erase_if(foreign_layouts_, [&](const auto& known) {
        return !present.contains(known.first);
    });
    // A pair no longer found is forgotten, so that it is reported again if
    // it comes back.
    foreign_last_ = report.foreign_attached;
    // Written after a complete look only, on change and at the first one,
    // so that a failed look never lowers the count (D-304).
    const std::uint64_t count = report.foreign_attached.size();
    if (complete && foreign_tag_.has_value() &&
        (count != foreign_written_value_ || !foreign_written_)) {
        write_own(*foreign_tag_, count, realtime_ns(), monotonic_ns());
        foreign_written_value_ = count;
        foreign_written_ = true;
    }
}

void GenerationHost::Impl::note_retain_health() {
    for (RetainHealthTags& tags : retain_health_) {
        bool failing = false;
        std::uint64_t failures = 0;
        for (const std::string& owner : tags.owners) {
            const RetainKeeper::Health health = keeper_->health(owner);
            failing = failing || health.failing;
            failures += health.write_failures;
        }
        const std::int64_t time_ns = realtime_ns();
        const std::int64_t mono_ns = monotonic_ns();
        if (!tags.written || failing != tags.failing_value) {
            write_own(tags.failing, failing ? 1U : 0U, time_ns, mono_ns);
            tags.failing_value = failing;
        }
        if (!tags.written || failures != tags.failures_value) {
            write_own(tags.write_failures, failures, time_ns, mono_ns);
            tags.failures_value = failures;
        }
        tags.written = true;
    }
}

void GenerationHost::Impl::note_regions_refused(CheckReport& report) {
    std::vector<RegionRefusal> procs;
    for (const Peer& peer : peers_) {
        if (const int error = peer.probe.refused_errno(); error != 0) {
            procs.push_back({.generation = open_.generation,
                             .kind = SCADA_REGION_PROC,
                             .index = peer.region.process_index,
                             .error = error,
                             .name = proc_region_name(peer.region.process),
                             .process = peer.region.process});
        }
    }
    RegionRefusal latest_tags;
    const std::uint64_t tags = keeper_->refusals(procs, latest_tags);
    // The keeper probes the `proc` regions of the current generation too:
    // each region counts once (D-271).
    const auto key = [](const RegionRefusal& refusal) {
        return std::pair{refusal.generation, refusal.index};
    };
    std::ranges::sort(procs, {}, key);
    const auto [first, last] = std::ranges::unique(procs, {}, key);
    procs.erase(first, last);
    RegionsRefused& refused = report.regions_refused;
    refused.now = procs.size() + tags;
    if (!procs.empty()) {
        refused.example = procs.front();
    } else if (tags != 0) {
        refused.example = latest_tags;
    }
    for (const WatchedQueue& queue : queues_) {
        if (queue.refused_errno != 0) {
            if (refused.now == 0) {
                refused.example = {
                    .generation = open_.generation,
                    .kind = SCADA_REGION_QUEUE,
                    .index = static_cast<std::uint16_t>(queue.queue_id),
                    .error = queue.refused_errno,
                    .name = queue.name,
                    .process =
                        peers_.at(queue.producer_process).region.process};
            }
            ++refused.now;
        }
    }
    refused.rose = refused.now > regions_refused_;
    const bool changed = refused.now != regions_refused_;
    regions_refused_ = refused.now;
    // Written on change, and once at the first check, so that a reader
    // finds the value GOOD (D-271).
    if (regions_refused_tag_.has_value() &&
        (changed || !regions_refused_written_)) {
        write_own(*regions_refused_tag_, refused.now, realtime_ns(),
                  monotonic_ns());
        regions_refused_written_ = true;
    }
}

void GenerationHost::Impl::judge_queue(WatchedQueue& queue,
                                       CheckReport& report) {
    if (!follow_region(open_.directory.get(), queue.name, queue.identity,
                       queue.region, queue.refused_errno) ||
        !queue.region.has_value()) {
        // A producer that is down may not have created it yet. One that is
        // up created it at attach; a check may fall into a recreation, so
        // a single miss is not reported.
        if (!queue.report_missing || peers_.at(queue.producer_process).down) {
            queue.missing_checks = 0;
        } else if (++queue.missing_checks == MISSING_CHECKS_REPORTED &&
                   !queue.missing_reported) {
            queue.missing_reported = true;
            report.queues.push_back(
                QueueChange{.queue = queue.name, .event = QueueEvent::MISSING});
        }
        return;  // nothing to judge
    }
    queue.missing_checks = 0;
    if (queue.missing_reported) {
        queue.missing_reported = false;
        report.queues.push_back(
            QueueChange{.queue = queue.name, .event = QueueEvent::FOUND});
    }
    const Peer& consumer = peers_.at(queue.consumer_process);
    const std::span<std::byte> proc =
        consumer.self ? proc_.bytes() : consumer.probe.bytes();
    const std::uint64_t* const cursor = cursor_field(proc, queue.queue_id);
    const std::span<std::byte> file = queue.region->memory.bytes();
    if (queue.file_seen && (queue.region->device != queue.last_device ||
                            queue.region->inode != queue.last_inode)) {
        QueueChange change{.queue = queue.name,
                           .event = QueueEvent::RECREATED,
                           .write_seq = queue_write_seq(file),
                           .capacity = queue.capacity};
        change.base_seq = queue_base(file);
        change.old_write_seq = queue.last_written;
        // The cursor at the last check of the old file, not now: the
        // consumer may have jumped to the new base since (review of PR
        // #77, B1).
        change.cursor = queue.last_cursor;
        change.cursor_known = queue.last_cursor_known;
        report.queues.push_back(change);
    } else if (const std::uint64_t written = queue_write_seq(file);
               queue.file_seen && written < queue.last_written) {
        // Only the producer writes `write_seq`, which only grows: in the
        // same file it fell through damage or a second writer, and ids may
        // repeat (decision D-51, condition C10).
        report.queues.push_back(
            QueueChange{.queue = queue.name,
                        .event = QueueEvent::WRITE_SEQ_FELL,
                        .write_seq = written,
                        .capacity = queue.capacity,
                        .old_write_seq = queue.last_written});
    }
    queue.file_seen = true;
    queue.last_device = queue.region->device;
    queue.last_inode = queue.region->inode;
    queue.last_written = queue_write_seq(file);
    queue.last_cursor_known = cursor != nullptr;
    if (cursor != nullptr) {
        queue.last_cursor = load_shared(*cursor, std::memory_order_acquire);
    }
    if (cursor == nullptr) {
        return;  // the consumer's region is missing
    }
    // Only a consumer that is RUNNING has set its cursors: a `proc` region
    // created anew holds 0 from its rename until attach sets them to
    // `write_seq` (section 9.2), and that is no broken queue (review of
    // PR #68). Acquire: pairs with the release store of the state.
    if (const std::optional<ProcFields> fields = read_proc_fields(proc);
        !fields.has_value() || fields->state != to_raw(ProcessState::RUNNING)) {
        return;
    }
    const std::span<std::byte> bytes = queue.region->memory.bytes();
    // Both sides may run while this reads: in this order neither can make
    // a valid pair look broken (queue_pair_broken). Acquire, as the two
    // sides load each other's field.
    const std::uint64_t written_before = queue_write_seq(bytes);
    const std::uint64_t read = load_shared(*cursor, std::memory_order_acquire);
    const std::uint64_t written_after = queue_write_seq(bytes);
    const bool broken =
        queue_pair_broken(written_before, read, written_after, queue.capacity);
    if (broken == queue.broken) {
        return;
    }
    queue.broken = broken;
    report.queues.push_back(QueueChange{
        .queue = queue.name,
        .event = broken ? QueueEvent::BROKEN : QueueEvent::NO_LONGER_BROKEN,
        .cursor = read,
        .write_seq = written_after,
        .capacity = queue.capacity,
        .replaced = read == DEAD_CURSOR,
    });
}

}  // namespace scada::tag

scada::tag::LostIds scada::tag::lost_ids(const QueueChange& change) noexcept {
    LostIds lost;
    lost.from = change.cursor_known ? change.cursor : 0;
    // A base bounds the ids of the old file only when it is not below the
    // old `write_seq`; below it the queue stops and nothing bounds the
    // posts after the last check (review of PR #77, F1).
    lost.bounded =
        change.base_seq.has_value() && *change.base_seq >= change.old_write_seq;
    lost.until = std::max(
        {change.base_seq.value_or(0), change.old_write_seq, lost.from});
    return lost;
}

namespace scada::tag {

void GenerationHost::Impl::note_late_beats(Peer& peer,
                                           CheckReport& report) const {
    // scada-tagd reads its own region too: while its heartbeat was late,
    // readers saw SCADA_E_TAGD_DOWN. That mapping is never replaced.
    const std::optional<LateBeats> beats =
        peer.self ? late_beats_of(proc_.bytes()) : peer.probe.late_beats();
    const std::uint64_t mapping = peer.self ? 0 : peer.probe.mappings();
    if (!beats.has_value()) {
        peer.late_seen.reset();
        return;
    }
    const bool baseline =
        !peer.late_seen.has_value() || peer.late_mapping != mapping;
    // Modulo 2^32: the count wraps.
    const std::uint32_t added =
        baseline ? beats->count : beats->count - *peer.late_seen;
    peer.late_seen = beats->count;
    peer.late_mapping = mapping;
    if (added == 0) {
        return;
    }
    report.late.push_back(LateHeartbeats{
        .process = peer.region.process,
        .added = added,
        .total = beats->count,
        .longest_gap_ns = beats->longest_gap_ns,
        .last_late_mono_ns = beats->last_late_mono_ns,
        .baseline = baseline,
    });
}

void GenerationHost::Impl::note_starts(Peer& peer, bool is_up, bool came_up,
                                       CheckReport& report) {
    if (came_up &&
        peer.ups_since_sample < std::numeric_limits<std::uint32_t>::max()) {
        ++peer.ups_since_sample;
    }
    if (!is_up) {
        // Sampled only while up: a life counts itself just before RUNNING,
        // so a sample while starting would be taken before the "up" it
        // belongs to. The previous sample stays.
        return;
    }
    const std::optional<std::uint32_t> starts = peer.probe.starts();
    if (!starts.has_value()) {
        // Not RUNNING any more since `observe`: sampled at the next check.
        return;
    }
    const std::uint64_t mapping = peer.probe.mappings();
    const bool baseline =
        !peer.starts_seen.has_value() || peer.starts_mapping != mapping;
    // Modulo 2^32: the count wraps.
    const std::uint32_t added = baseline ? 0U : *starts - *peer.starts_seen;
    const std::uint32_t seen = std::exchange(peer.ups_since_sample, 0U);
    peer.starts_seen = starts;
    peer.starts_mapping = mapping;
    if (added == 0) {
        return;
    }
    // Each check that found the process up after it was down accounts for
    // one of the lives, which scada-tagd saw as down and up; the others
    // came and went between two checks. A down and up without a restart
    // (a heartbeat that came back) also counts, so `unseen` is a lower
    // bound.
    const std::uint32_t unseen = added - std::min(added, seen);
    report.restarts.push_back(Restarts{
        .process = peer.region.process,
        .added = added,
        .unseen = unseen,
        .total = *starts,
    });
}

std::optional<bool> GenerationHost::Impl::is_down(
    std::string_view process) const noexcept {
    const auto peer = std::ranges::find_if(peers_, [&](const Peer& candidate) {
        return candidate.region.process == process;
    });
    if (peer == peers_.end()) {
        return std::nullopt;
    }
    return load_shared(down_flag(*peer), std::memory_order_acquire) != 0U;
}

namespace {

// RESOURCE_EXHAUSTED for an allocation that failed inside `start` or
// `change`, with `detail` saying so if that can still be had.
Status out_of_memory(std::string& detail) noexcept {
    try {
        detail = "out of memory";
    } catch (const std::bad_alloc&) {
        detail.clear();
    }
    return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
}

}  // namespace

GenerationHost::GenerationHost(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

GenerationHost::~GenerationHost() = default;
GenerationHost::GenerationHost(GenerationHost&&) noexcept = default;
GenerationHost& GenerationHost::operator=(GenerationHost&&) noexcept = default;

Status GenerationHost::change(const TagSet& tag_set, std::string& detail) {
    // Initialised from the lambda, not assigned in a try: GCC 13 with
    // optimisation then sees no path on which the unique_ptr is moved from
    // uninitialised storage (-Wmaybe-uninitialized, PR 355).
    Result<std::unique_ptr<Impl>> next =
        [&]() -> Result<std::unique_ptr<Impl>> {
        try {
            return impl_->change(tag_set, detail);
        } catch (const std::bad_alloc&) {
            // Before anything of the new generation was created, or while it
            // was being made and removed again: this host is unchanged.
            return out_of_memory(detail);
        }
    }();
    if (!next.ok()) {
        return next.status();
    }
    impl_->leave();
    // The old host unmaps its regions and releases the lock of its
    // `proc.tagd`; the base directory stays locked through the duplicate.
    impl_ = std::move(next).value();
    return {};
}

Result<GenerationHost> GenerationHost::start(const TagSet& tag_set,
                                             const HostOptions& options,
                                             std::string& detail) {
    HostStartFailure ignored = HostStartFailure::NONE;
    return start(tag_set, options, detail, ignored);
}

Result<GenerationHost> GenerationHost::start(const TagSet& tag_set,
                                             const HostOptions& options,
                                             std::string& detail,
                                             HostStartFailure& failure) {
    failure = HostStartFailure::NONE;
    // Initialised from the lambda, as in `change`.
    Result<std::unique_ptr<Impl>> impl =
        [&]() -> Result<std::unique_ptr<Impl>> {
        try {
            return Impl::start(tag_set, options, detail, failure);
        } catch (const std::bad_alloc&) {
            // No exception leaves the library (coding standard, section 7). A
            // generation already switched to is whole: the next start reuses
            // it (D-262).
            return out_of_memory(detail);
        }
    }();
    if (!impl.ok()) {
        if (failure == HostStartFailure::NONE) {
            failure = HostStartFailure::OTHER;
        }
        return impl.status();
    }
    return GenerationHost(std::move(impl).value());
}

std::uint64_t GenerationHost::generation() const noexcept {
    return impl_->generation();
}

bool GenerationHost::reused() const noexcept {
    return impl_->reused();
}

const std::vector<std::string>& GenerationHost::notes() const noexcept {
    return impl_->notes();
}

const ClockWait& GenerationHost::clock_wait() const noexcept {
    return impl_->clock_wait();
}

std::uint32_t GenerationHost::heartbeat_check_ms() const noexcept {
    return impl_->heartbeat_check_ms();
}

std::uint32_t GenerationHost::heartbeat_timeout_ms() const noexcept {
    return impl_->heartbeat_timeout_ms();
}

void GenerationHost::heartbeat(std::int64_t now_mono_ns) noexcept {
    impl_->heartbeat(now_mono_ns);
}

CheckReport GenerationHost::check(std::int64_t now_mono_ns) {
    try {
        return impl_->check(now_mono_ns);
    } catch (const std::bad_alloc&) {
        // No exception leaves the library (#331, D-262). What the check
        // did is not reported; what it left undone, the next one does.
        CheckReport report;
        report.out_of_memory = true;
        impl_->note_watch_failures(report);
        return report;
    }
}

std::optional<bool> GenerationHost::is_down(
    std::string_view process) const noexcept {
    return impl_->is_down(process);
}

CheckReport GenerationHost::flush_retained() {
    return impl_->flush_retained();
}

CheckReport GenerationHost::wait_retained_written() {
    return impl_->wait_retained_written();
}

void GenerationHost::set_check_period(std::int64_t period_ns) noexcept {
    impl_->set_check_period(period_ns);
}

Status GenerationHost::set_config(std::uint64_t config_id,
                                  std::int64_t state) noexcept {
    return impl_->set_config(config_id, state);
}

void GenerationHost::stop() noexcept {
    impl_->stop();
}

}  // namespace scada::tag
