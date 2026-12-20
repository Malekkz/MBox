#ifndef SCADA_DRIVER_SRC_EVENT_LIMIT_H
#define SCADA_DRIVER_SRC_EVENT_LIMIT_H

// The rate limit of a worker's device and channel records (driver interface
// contract 11.3; D-148, D-314). Per kind of record and key (a device for a
// keyed kind; none for a keyless kind, a channel's):
// - the first event of a period makes a first record, which waits in a
//   queue, oldest first, until the caller has room for it; events of the
//   same kind and key that come while it waits join it;
// - the events after it, within its period, are held and counted; after the
//   period they make one summary, due oldest first.
// The caller (EventLog) takes first records and due summaries as its
// channel's budget lets it, and alternates the two classes (D-314). Each
// held count keeps the wall time of its first and its latest event.
//
// LogLimit (log_limit.h) is the simpler limit of the driver's other logs.
//
// One per worker, made at set-up; nothing after the constructor allocates.

#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"

#include <cstddef>
#include <cstdint>
#include <limits>

namespace scada::driver::detail {

// The events of one kind and key that a record stands for.
struct HeldEvents {
    std::size_t kind = 0;
    std::size_t key = 0;
    std::uint64_t count = 0;
    std::int64_t first_wall_ns = 0;  // the wall time of the first of them
    std::int64_t last_wall_ns = 0;   // and of the latest
    bool first = false;              // a first record, not a summary

    friend bool operator==(const HeldEvents&, const HeldEvents&) = default;
};

class EventLimit {
public:
    // Entries for `kinds` kinds of record: one per key, keys 0 to
    // `keys` - 1, for a keyed kind; one, with key `keys`, for each of the
    // `keyless_count` keyless kinds from `keyless_first` (a channel's). No
    // entry for a key a kind cannot have, so that a reload's second log
    // stays small (D-314). `period_ns` is at least 1. May throw
    // std::bad_alloc.
    EventLimit(std::size_t kinds, std::size_t keys, std::int64_t period_ns,
               std::size_t keyless_first, std::size_t keyless_count);

    // How `admit` took the events.
    enum class Admit : std::uint8_t {
        FIRST,   // a new first record, now waiting in the queue
        JOINED,  // added to the first record that waits
        HELD,    // held for the summary of the period
        OUT,     // a kind or key out of range: not taken
    };

    // Takes `count` events (at least 1) of `kind` and `key` at `now_ns`
    // (monotonic), the latest at `wall_ns`.
    SCADA_RT Admit admit(std::size_t kind, std::size_t key, std::int64_t now_ns,
                         std::int64_t wall_ns, std::uint64_t count) noexcept;

    // True if a first record waits. Constant time.
    SCADA_RT [[nodiscard]] bool first_waits() const noexcept {
        return waiting_ != 0;
    }

    // Takes the oldest waiting first record into `out`; false when none
    // waits. Constant time.
    SCADA_RT bool take_first(HeldEvents& out) noexcept;

    // False if no summary can be due at `now_ns`; true if one may be (the
    // next `take_summary` tells). Constant time.
    SCADA_RT [[nodiscard]] bool summary_may_be_due(
        std::int64_t now_ns) const noexcept {
        return now_ns >= next_due_ns_;
    }

    // Takes the summary whose period ended first by `now_ns` (then the
    // lowest kind and key) into `out` and starts its next period; false when
    // none is due. Scans the entries: call it only with room to log it.
    SCADA_RT bool take_summary(std::int64_t now_ns, HeldEvents& out) noexcept;

    // Puts back a first record or summary that `take_first` or
    // `take_summary` gave but that could not be logged (a full queue): a
    // first record waits again at the head of the queue; a summary's
    // events are held again for the end of the current period (PR 182 M2).
    SCADA_RT void put_back(const HeldEvents& events) noexcept;

    // Takes one held count, a first record or a summary, due or not, into
    // `out`; false when none is held. For the stop, so that no count is
    // lost.
    SCADA_RT bool next_held(HeldEvents& out) noexcept;

    // True if any count is held.
    SCADA_RT [[nodiscard]] bool holds() const noexcept;

    // The scans of the entries made so far (`take_summary` and the search
    // for the next due time): for the tests of the cheap path (D-314).
    [[nodiscard]] std::uint64_t scans() const noexcept { return scans_; }

private:
    static constexpr std::int64_t IDLE =
        std::numeric_limits<std::int64_t>::min();

    struct Entry {
        std::int64_t until_ns = IDLE;  // end of the current period
        std::uint64_t held = 0;        // events held in it
        std::int64_t first_wall_ns = 0;
        std::int64_t last_wall_ns = 0;
    };

    // Whether `kind` and `key` have an entry.
    [[nodiscard]] bool has(std::size_t kind, std::size_t key) const noexcept;
    // The entry of `kind` and `key`, which `has`; and back.
    [[nodiscard]] std::size_t index(std::size_t kind,
                                    std::size_t key) const noexcept;
    void kind_and_key(std::size_t slot, std::size_t& kind,
                      std::size_t& key) const noexcept;
    static void hold(Entry& entry, std::int64_t wall_ns,
                     std::uint64_t count) noexcept;
    void take(std::size_t slot, bool first, HeldEvents& out) noexcept;
    // Sets `next_due_ns_` to the earliest end of a period with a held
    // summary, or never.
    void find_next_due() noexcept;
    void push_back(std::size_t slot) noexcept;
    void push_front(std::size_t slot) noexcept;

    std::size_t kinds_;
    std::size_t keys_;
    std::size_t keyless_first_;
    std::size_t keyless_count_;
    std::int64_t period_ns_;
    // Large containers (D-240): a channel of many devices makes them tens
    // of KiB or more, and a generation change must add no memory.
    LargeVector<Entry> entries_;            // fixed size
    LargeVector<std::uint8_t> waiting_in_;  // 1 while a first record waits
    // The waiting first records, oldest first: a ring of entry indices, one
    // place per entry. A slot whose record was taken otherwise (the stop)
    // is passed over.
    LargeVector<std::uint32_t> queue_;
    std::size_t head_ = 0;
    std::size_t queued_ = 0;
    std::size_t waiting_ = 0;  // entries marked in `waiting_in_`
    // No summary is due before this time: the earliest end of a period
    // with a held summary, or earlier, never later.
    std::int64_t next_due_ns_ = std::numeric_limits<std::int64_t>::max();
    std::uint64_t scans_ = 0;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_EVENT_LIMIT_H
