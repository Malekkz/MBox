#include "pending_texts.h"

#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/sample_processing.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <new>
#include <span>
#include <utility>

namespace scada::driver::detail {

// A length fits its byte, and the entry stays as small as D-238 states.
constexpr std::size_t PENDING_TEXT_BYTES = 32;
static_assert(SCADA_STRING_MAX <= std::numeric_limits<std::uint8_t>::max());
static_assert(sizeof(PendingText) <= PENDING_TEXT_BYTES);

namespace {

std::size_t strings_of(const CompiledChannel& channel) noexcept {
    std::size_t strings = 0;
    for (const CompiledDevice& device : channel.devices) {
        strings += static_cast<std::size_t>(std::count_if(
            device.points.begin(), device.points.end(), [](const auto& point) {
                return point.rules.tag_type == tag::TagType::STRING;
            }));
    }
    return strings;
}

}  // namespace

std::size_t pending_capacity(const CompiledChannel& channel) noexcept {
    const std::size_t strings = strings_of(channel);
    // Each STRING point has at most one pending write that is not a repeat
    // within a delivery, and a step makes at most one delivery, whose
    // repeats are fewer than its samples (D-237).
    return strings == 0 ? 0 : strings + delivery_capacity(channel);
}

std::size_t pending_text_bytes(const CompiledChannel& channel,
                               std::span<const DeviceCaps> caps) noexcept {
    const std::size_t strings = strings_of(channel);
    if (strings == 0) {
        return 0;
    }
    std::size_t bound = 0;
    for (const DeviceCaps& each :
         caps.first(std::min(caps.size(), channel.devices.size()))) {
        bound = std::max(bound, decoded_text_bound(each));
    }
    bound = std::min(bound, MAX_DECODED_TEXT_BYTES);
    // A delivery's VALUE copies take at most its device's bound (DI 5.1);
    // a view a repeat changes is copied once, before a VALUE sample within
    // the bound (each costs a byte at least), at most once per point and
    // per sample of the delivery (D-238).
    const std::size_t changed =
        std::min({bound, delivery_capacity(channel), strings});
    return bound + (changed * SCADA_STRING_MAX);
}

PendingRoom pending_room(const CompiledChannel& channel,
                         std::span<const DeviceCaps> caps,
                         std::size_t handles) {
    PendingRoom room;
    const std::size_t texts = pending_capacity(channel);
    // A channel without a STRING point writes no pending write: it gets no
    // room at all, and its tree costs what it did before D-237.
    if (texts > 0) {
        room.texts.reserve(texts);
        room.bytes.resize(pending_text_bytes(channel, caps));
        room.last.assign(handles, NO_PENDING);
    }
    return room;
}

Result<PendingRoom> try_pending_room(const CompiledChannel& channel,
                                     std::span<const DeviceCaps> caps,
                                     std::size_t handles) noexcept {
    try {
        return pending_room(channel, caps, handles);
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED,
                      "no memory for the pending STRING writes"};
    }
}

PendingTexts::PendingTexts(PendingRoom room) noexcept
    : texts_(std::move(room.texts)),
      arena_(std::move(room.bytes)),
      last_(std::move(room.last)) {}

void PendingTexts::delivery_begins() noexcept {
    ++delivery_;
    in_delivery_ = true;
}

void PendingTexts::sample_begins(std::size_t slot,
                                 std::size_t text_bytes) noexcept {
    next_text_bytes_ = text_bytes;
    if (text_bytes == TagSink::NO_TEXT || slot >= last_.size() ||
        last_[slot] == NO_PENDING) {
        return;  // the point's text stays, or no write of it waits
    }
    const PendingText& last = texts_[last_[slot]];
    // Only writes of this delivery are kept beside the coming one; an
    // earlier one is replaced by it (D-237). They view the text the point
    // had before the delivery, all the same bytes: one copy for them all,
    // at most once per point and delivery, since writes after a copy show
    // the copy (add; D-238).
    if (!in_delivery_ || last.delivery != delivery_ || in_arena(last.text)) {
        return;
    }
    const char* const copy = copy_text(last.text, last.length);
    for (std::uint32_t index = last_[slot];
         index != NO_PENDING && !in_arena(texts_[index].text);
         index = texts_[index].prev) {
        texts_[index].text = copy;
    }
}

void PendingTexts::add(std::size_t slot, const TagWrite& write) noexcept {
    PendingText& text = pending_of(slot);
    text.delivery = in_delivery_ ? delivery_ : 0;
    text.quality = static_cast<std::uint8_t>(write.quality);
    text.flags = write.flags;
    text.source_time_ns = write.source_time_ns;
    const std::size_t length =
        std::min<std::size_t>(write.value.text.size(), SCADA_STRING_MAX);
    text.length = static_cast<std::uint8_t>(length);
    // A VALUE sample of a delivery whose text came from its bytes is
    // copied: a repeat would change the point's text under a view. Any
    // other text is the engine's, as it stays until the point's next
    // processing, which replaces this write or copies it first (D-238).
    const bool copy = in_delivery_ && next_text_bytes_ != TagSink::NO_TEXT &&
                      length <= next_text_bytes_;
    if (copy) {
        text.text = copy_text(write.value.text.data(), length);
    } else if (text.prev != NO_PENDING && in_arena(texts_[text.prev].text)) {
        text.text = texts_[text.prev].text;  // the same text, copied
    } else {
        text.text = write.value.text.data();
    }
    next_text_bytes_ = TagSink::NO_TEXT;
}

void PendingTexts::rebind(PendingRoom& room) noexcept {
    if (!texts_.empty()) {
        // Drained first (D-238): a pending write would view the old
        // engine's text.
        panic("a rebind with STRING writes pending");
    }
    std::swap(texts_, room.texts);
    std::swap(arena_, room.bytes);
    std::swap(last_, room.last);
    arena_used_ = 0;
}

PendingText& PendingTexts::pending_of(std::size_t slot) noexcept {
    // Found at once: a loss writes every point of a channel in one step,
    // and a search of the pending writes for each made that step
    // quadratic in its STRING points (D-237).
    if (slot >= last_.size()) {
        // A STRING write on a writer made without a STRING point.
        panic("more pending STRING writes than pending_capacity");
    }
    std::uint32_t& last = last_[slot];
    // A repeat within the delivery gets a write of its own; any other
    // write replaces the point's last one (D-237).
    std::uint32_t prev = NO_PENDING;
    if (last != NO_PENDING) {
        PendingText& found = texts_[last];
        if (!in_delivery_ || found.delivery != delivery_) {
            found.prev = NO_PENDING;
            return found;
        }
        prev = last;
    }
    if (texts_.size() == texts_.capacity()) {
        // pending_capacity bounds every step: the writer was made, or
        // rebound, for another channel than the engine's.
        panic("more pending STRING writes than pending_capacity");
    }
    last = static_cast<std::uint32_t>(texts_.size());
    PendingText& text = texts_.emplace_back();
    text.slot = static_cast<std::uint32_t>(slot);
    text.prev = prev;
    return text;
}

const char* PendingTexts::copy_text(const char* text,
                                    std::size_t length) noexcept {
    if (length > arena_.size() - arena_used_) {
        // pending_text_bytes bounds a step's copies (D-238).
        panic("more pending STRING bytes than pending_text_bytes");
    }
    char* const place =
        std::next(arena_.data(), static_cast<std::ptrdiff_t>(arena_used_));
    std::copy_n(text, length, place);
    arena_used_ += length;
    return place;
}

bool PendingTexts::in_arena(const char* text) const noexcept {
    const char* const first = arena_.data();
    const char* const end =
        std::next(first, static_cast<std::ptrdiff_t>(arena_.size()));
    return std::less_equal<const char*>{}(first, text) &&
           std::less<const char*>{}(text, end);
}

}  // namespace scada::driver::detail
