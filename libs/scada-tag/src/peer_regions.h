#ifndef SCADA_TAG_PEER_REGIONS_H
#define SCADA_TAG_PEER_REGIONS_H

// The regions of other processes, mapped read-only on demand
// (docs/contracts/tag-database.md, section 11.2, last paragraph). A region
// that is missing, not ready or fails a check of section 3.1 is not an
// error: it reads as missing and is looked for again later. Private to
// libscada-tag.

#include "header_view.h"
#include "region_file.h"

#include "scada/common/realtime.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace scada::tag {

// The shortest time between two looks at one region, in ns (section 11.2:
// at most once a second for each missing region).
inline constexpr std::int64_t PEER_RETRY_INTERVAL_NS = 1'000'000'000;

// How often one region may be mapped anew because its file was replaced. A
// replaced mapping stays until this object is destroyed, because a reader
// may still be using it; the limit bounds the memory a process that keeps
// replacing its region can take from its readers. Beyond it the region
// reads as missing until the reader attaches again.
inline constexpr std::uint32_t MAX_MAPPINGS_PER_REGION = 16;

// One mapping of a region. For a queue region its descriptor is kept, and
// `whole` turns false, for good, once a look found the file changed in size
// (by name, or for a file no longer under the name by `fstat` on that
// descriptor): reading such a mapping can end the process with SIGBUS
// (section 3.3). Set before any newer mapping of the slot is published.
struct PeerMapping {
    OpenedRegion region;
    const void* slot = nullptr;  // the slot it belongs to
    mutable std::atomic<bool> whole{true};
};

// The regions of other processes a context could not map (contract 3.3,
// 2.2; #117): the values of scada_map_status.
struct MapRefusals {
    std::uint64_t refused = 0;      // refusals since construction; wraps
    std::int64_t last_mono_ns = 0;  // of the latest; 0 if none
    int last_errno = 0;             // of the latest; 0 if none
    std::uint8_t last_kind = 0;     // SCADA_REGION_* of the latest; 0 if none
    std::uint16_t last_index = 0;   // owner, queue or process index
    std::uint32_t refused_now = 0;  // regions whose latest look was refused
};

// The region a refusal names in scada_map_status (contract 13, 2.2).
struct RefusedRegion {
    std::uint8_t kind = 0;    // SCADA_REGION_*
    std::uint16_t index = 0;  // owner index, queue id or process index
};

// The SCADA_REGION_* value and index of the region `identity` describes:
// the owner index for TAGS, STRINGS and CHANGES, the queue id for EVENTS,
// CMD and RESULT, the process index (kept in `owner_index`) for PROC.
// SCADA_REGION_NONE with index 0 for the header, which is no region of
// another process, and for a value that is no kind.
[[nodiscard]] RefusedRegion refused_region(
    const RegionIdentity& identity) noexcept;

// How often a pre-fault interrupted by a signal is tried again.
inline constexpr int PREFAULT_ATTEMPTS = 16;

// Calls `prefault_once` (returning 0, or the errno of a failed pre-fault)
// again after EINTR, at most PREFAULT_ATTEMPTS times, and returns its last
// result. EINTR is not a refusal (contract 3.3).
template <typename PrefaultOnce>
[[nodiscard]] int prefault_retrying(PrefaultOnce prefault_once) noexcept {
    int error = prefault_once();
    for (int attempt = 1; attempt < PREFAULT_ATTEMPTS && error == EINTR;
         ++attempt) {
        error = prefault_once();
    }
    return error;
}

// The errno a failed pre-fault counts as a refusal with: ENOMEM and EFAULT
// are refusals; 0 (not a refusal) for anything else, EINVAL and EINTR
// included (contract 3.3).
[[nodiscard]] int prefault_refusal(int error) noexcept;

// One slot for every region the header of a generation lists. Safe to use
// from several threads: `bytes` from any thread at any time, `want` and
// `refresh` from threads that may block.
class PeerRegions {
public:
    // Slots for the regions of the generation `contents` describes.
    // Nothing is mapped yet.
    explicit PeerRegions(const HeaderContents& contents);

    ~PeerRegions();
    PeerRegions(const PeerRegions&) = delete;
    PeerRegions& operator=(const PeerRegions&) = delete;
    PeerRegions(PeerRegions&&) = delete;
    PeerRegions& operator=(PeerRegions&&) = delete;

    // The slot of a region. Each index must be below the count of the
    // header; a slot of `strings_slot` exists only for an owner with string
    // slots. A wrong index ends the process.
    [[nodiscard]] std::size_t proc_slot(std::size_t process_index) const;
    [[nodiscard]] std::size_t tags_slot(std::size_t owner_index) const;
    [[nodiscard]] std::size_t strings_slot(std::size_t owner_index) const;
    [[nodiscard]] std::size_t changes_slot(std::size_t owner_index) const;
    [[nodiscard]] std::size_t queue_slot(std::size_t queue_id) const;

    // Asks for the region of `slot`: it is looked for now, in the
    // generation directory open as `dir_fd`, and from then on by `refresh`.
    // Calling it again for a slot whose region is mapped does nothing; for
    // one still missing it looks again now (one `fstatat`). Not real-time.
    void want(int dir_fd, std::size_t slot, std::int64_t now_mono_ns);

    // True once `slot` was asked for, by `want` or, for the `proc` slot of
    // a queue's producer, by the look that mapped the queue's file
    // (`look_at_producer`), whether or not the region is there. Tells a tag
    // that was never resolved in this context from one whose owner is down
    // (contract, section 6.2); only tag regions are asked about. False for
    // a slot that is none.
    SCADA_RT [[nodiscard]] bool asked(std::size_t slot) const noexcept;

    // The mapped bytes of the region of `slot`, read-only and brought into
    // memory, or an empty span while the region is missing. The span stays
    // valid until this object is destroyed, also when the region is mapped
    // anew meanwhile. Storing through it ends the process with a signal.
    SCADA_RT [[nodiscard]] std::span<std::byte> bytes(
        std::size_t slot) const noexcept;

    // The mapping of `slot` that `bytes` gives, or null while the region is
    // missing (and for a slot that is none). Valid until this object is
    // destroyed, also when the region is mapped anew meanwhile.
    SCADA_RT [[nodiscard]] const PeerMapping* mapping(
        std::size_t slot) const noexcept;

    // True once `slot` reached MAX_MAPPINGS_PER_REGION and a further file
    // under its name was not mapped. Never cleared. False for a slot that is
    // none.
    SCADA_RT [[nodiscard]] bool at_mapping_limit(
        std::size_t slot) const noexcept;

    // Looks again at every region that was asked for and not looked at for
    // PEER_RETRY_INTERVAL_NS: a missing one is mapped if it is there now, a
    // mapped one whose file is gone or was replaced is dropped or mapped
    // anew. Returns how many slots changed. Called from scada_tag_notify
    // and scada_tag_status; not real-time.
    std::size_t refresh(int dir_fd, std::int64_t now_mono_ns);

    // As `refresh`, but looks only if no other thread is looking: returns
    // 0 at once while another one holds the lock. For scada_tag_notify,
    // which must not wait while a consumer maps and prefaults a region.
    std::size_t try_refresh(int dir_fd, std::int64_t now_mono_ns);

    // Looks at the region of `slot`, which was asked for with `want`, now,
    // whenever `refresh` would look next: for scada-tagd, which reads the
    // RETAIN tags at every liveness check and must find a region that has
    // just appeared within that time (contract, section 12: RETAIN_NOW
    // within 1 second). True if what `bytes` returns changed. Nothing for a
    // slot that was not asked for. Not real-time.
    bool look_now(int dir_fd, std::size_t slot);

    // The refusals so far (contract 3.3): a region whose name a look found
    // but whose `open` failed with EMFILE, ENFILE, EACCES or ENOMEM, `mmap`
    // with ENOMEM, EAGAIN or EACCES, or pre-fault with ENOMEM or EFAULT.
    // Every look and this call hold `mutex_`, so the latest refusal's four
    // fields are one refusal's. It can wait behind a look that is
    // pre-faulting a large region. Not real-time.
    [[nodiscard]] MapRefusals refusals();

private:
    struct Slot {
        std::string name;
        RegionIdentity identity;
        bool exists = false;  // the header lists this region
        // What follows is guarded by `mutex_`.
        bool wanted = false;
        std::int64_t next_look_mono_ns = 0;
        std::uint32_t mappings = 0;
        // Points into `mappings_`, or null while the region is missing.
        // Written under `mutex_`, read without it.
        std::atomic<const PeerMapping*> current{nullptr};
        // Set by `want` under `mutex_`, read without it; never cleared.
        std::atomic<bool> asked{false};
        // Written by `look` under `mutex_`, read without it.
        std::atomic<bool> at_limit{false};
        // The latest look was a refusal. Guarded by `mutex_`.
        bool refused = false;
    };

    [[nodiscard]] std::size_t checked(std::size_t slot) const;

    // The loop of `refresh`, with `mutex_` held.
    std::size_t refresh_locked(int dir_fd, std::int64_t now_mono_ns);

    // Looks at one slot. True if what `bytes` returns changed. A queue
    // slot that gets a new mapping also looks at its producer's `proc`
    // slot (`look_at_producer`).
    bool look(int dir_fd, Slot& slot);
    // `look` without the look at the producer.
    bool look_slot(int dir_fd, Slot& slot);
    // Asks for the `proc` slot of the producer of the queue slot `slot`, if
    // nobody has, and looks at it now; nothing for another slot. Under
    // `mutex_`.
    void look_at_producer(int dir_fd, const Slot& slot);
    [[nodiscard]] static bool is_queue(const Slot& slot) noexcept;
    // Marks every kept mapping of the queue slot `slot` whose file changed
    // size (`PeerMapping::whole`). Under `mutex_`.
    void check_kept(const Slot& slot) noexcept;
    // Records a refusal of `slot` with `error`, or, for `error` 0, that its
    // latest look was none. Under `mutex_`.
    void note_look(Slot& slot, int error) noexcept;

    std::size_t process_count_ = 0;
    std::size_t owner_count_ = 0;
    std::vector<Slot> slots_;  // never resized after construction

    std::mutex mutex_;
    friend class PeerRegionsTestAccess;  // holds `mutex_` in a unit test
    std::vector<std::size_t> wanted_;    // guarded by mutex_
    // Every mapping ever made, kept until destruction. Guarded by mutex_.
    std::vector<std::unique_ptr<PeerMapping>> mappings_;
    MapRefusals refusals_;  // guarded by mutex_
};

}  // namespace scada::tag

#endif  // SCADA_TAG_PEER_REGIONS_H
