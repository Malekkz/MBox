#ifndef SCADA_DRIVER_SRC_PENDING_TEXTS_H
#define SCADA_DRIVER_SRC_PENDING_TEXTS_H

// The pending STRING writes of a channel's tag writer (D-237, D-238), apart
// from the tag library, so that a test's sink keeps them as the writer
// does and checks each write against the text it was given.

#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/sample_processing.h"
#include "scada/tag/scada_tag.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace scada::driver::detail {

// No pending write: an entry of PendingRoom::last.
constexpr std::uint32_t NO_PENDING = UINT32_MAX;

// A STRING write that waits for the cycle's notify, since
// `scada_tag_write_string` is not real-time. Its text is not held here
// (D-238): `text` views the point's text in the engine (PointState::text)
// for a write the point's next processing replaces, or a copy in the
// arena for a VALUE sample of a delivery and for the views a VALUE repeat
// of the delivery would change. 32 bytes: one is reserved for each sample
// of a channel's largest delivery (pending_capacity).
struct PendingText {
    std::int64_t source_time_ns = 0;
    const char* text = nullptr;
    // The point's index in the writer's handles, which gives its tag.
    std::uint32_t slot = NO_PENDING;
    // The point's write before this one in the same delivery, NO_PENDING
    // for its first: the views a VALUE repeat changes are found by it.
    std::uint32_t prev = NO_PENDING;
    // The delivery that wrote it (PendingTexts::delivery_begins), 0 for a
    // write outside one. Wraps after 2^32 deliveries, long after the write
    // is gone: the pending writes are written and emptied at every step.
    std::uint32_t delivery = 0;
    std::uint16_t flags = 0;
    std::uint8_t quality = 0;
    std::uint8_t length = 0;  // at most SCADA_STRING_MAX
};

// The pending STRING writes a tag writer of `channel` can hold in one step:
// one per STRING point, and, with any, one more per sample of the
// channel's largest delivery (delivery_capacity), for the repeats of a
// point within it (#293, D-237).
[[nodiscard]] std::size_t pending_capacity(
    const CompiledChannel& channel) noexcept;

// The bytes of the arena of a tag writer of `channel`, whose devices have
// `caps` (D-238): the largest decoded-text bound of its devices, for the
// copies of one delivery's VALUE samples, and SCADA_STRING_MAX bytes for
// each view a repeat may change, at most one per VALUE sample within the
// bound, per point and per sample of the delivery. 0 without a STRING
// point.
[[nodiscard]] std::size_t pending_text_bytes(
    const CompiledChannel& channel, std::span<const DeviceCaps> caps) noexcept;

// The room of a channel's pending STRING writes: `texts` empty with the
// capacity of pending_capacity; `bytes`, the arena, pending_text_bytes
// long; and `last`, for each point handle, its last pending write in
// `texts` or NO_PENDING, so that a write finds it at once (D-237, D-238).
struct PendingRoom {
    LargeVector<PendingText> texts;  // large containers (D-240)
    LargeVector<char> bytes;
    LargeVector<std::uint32_t> last;
};

// The room for `channel`, whose devices have `caps` and whose writer has
// `handles` point handles; none for a channel without a STRING point.
// Allocates: a std::bad_alloc goes to the caller.
[[nodiscard]] PendingRoom pending_room(const CompiledChannel& channel,
                                       std::span<const DeviceCaps> caps,
                                       std::size_t handles);

// pending_room for a worker's start, which may not throw: RESOURCE_EXHAUSTED
// without memory, a clean start failure. The room is up to about 17 MiB
// at a 1 MiB decoded-text bound (D-238).
[[nodiscard]] Result<PendingRoom> try_pending_room(
    const CompiledChannel& channel, std::span<const DeviceCaps> caps,
    std::size_t handles) noexcept;

// The pending STRING writes of one channel, in a room made at the start or
// at a reload; nothing here allocates. Within one delivery, each sample of
// a point gets a write of its own, in order, so that a consumer sees every
// change (#293); any other write replaces the point's last pending one.
// More writes than pending_capacity, or more bytes than the arena, is a
// broken invariant: the process ends (scada::panic).
class PendingTexts {
public:
    PendingTexts() = default;  // no room: a channel without a STRING point
    explicit PendingTexts(PendingRoom room) noexcept;

    // The samples of one delivery follow; it has ended (D-237).
    SCADA_RT void delivery_begins() noexcept;
    SCADA_RT void delivery_ends() noexcept { in_delivery_ = false; }

    // As TagSink::sample_begins, for the point at `slot` (NO_PENDING for a
    // point without a tag): when `text_bytes` is not TagSink::NO_TEXT and
    // the point's pending writes of this delivery view its text, the text
    // is copied into the arena once, and they all point to the copy,
    // before it changes.
    SCADA_RT void sample_begins(std::size_t slot,
                                std::size_t text_bytes) noexcept;

    // The STRING write `write` of the point at `slot`. Its text is copied
    // for a VALUE sample of a delivery whose text is within the sample's
    // bytes (sample_begins). A write of a delivery after the point's copy
    // in it shows that copy, the same text, since only a VALUE sample
    // changes it. Any other is viewed: it is the engine's text of the
    // point, which stays as it is until the point's next processing
    // replaces this write or copies it first.
    SCADA_RT void add(std::size_t slot, const TagWrite& write) noexcept;

    // Hands each pending write to `write`, in order, then empties them and
    // the arena. `write` must not call back into this object.
    template <class Write>
    void drain(const Write& write) noexcept {
        for (const PendingText& text : texts_) {
            if (text.slot < last_.size()) {
                last_[text.slot] = NO_PENDING;
            }
            write(text);
        }
        texts_.clear();  // keeps its capacity
        arena_used_ = 0;
    }

    // At a reload: `room` swapped in, the old room left in it to be freed.
    // No write may be pending (drain first): a pending write views the old
    // engine's text, and is a broken invariant here.
    SCADA_RT void rebind(PendingRoom& room) noexcept;

    [[nodiscard]] bool empty() const noexcept { return texts_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return texts_.size(); }
    // Bytes of the arena in use, and its size (for the tests).
    [[nodiscard]] std::size_t arena_used() const noexcept {
        return arena_used_;
    }
    [[nodiscard]] std::size_t arena_size() const noexcept {
        return arena_.size();
    }

private:
    SCADA_RT [[nodiscard]] PendingText& pending_of(std::size_t slot) noexcept;
    SCADA_RT [[nodiscard]] const char* copy_text(const char* text,
                                                 std::size_t length) noexcept;
    [[nodiscard]] bool in_arena(const char* text) const noexcept;

    LargeVector<PendingText> texts_;   // capacity: pending_capacity
    LargeVector<char> arena_;          // pending_text_bytes long
    LargeVector<std::uint32_t> last_;  // PendingRoom::last
    std::size_t arena_used_ = 0;
    // The `text_bytes` of the sample being processed (sample_begins).
    std::size_t next_text_bytes_ = TagSink::NO_TEXT;
    std::uint32_t delivery_ = 0;  // the last delivery's number
    bool in_delivery_ = false;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_PENDING_TEXTS_H
