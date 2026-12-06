#include "tag_writer.h"

#include "scada/common/panic.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "system_tags.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace scada::driver::detail {
namespace {

// The flags of the 9.1 write of a tag that holds `stored`: NOT_INIT, and
// SUBSTITUTED if the stored value carries it.
std::uint16_t kept_flags(const scada_value& stored) noexcept {
    return static_cast<std::uint16_t>(
        SCADA_FLAG_NOT_INIT | (stored.quality_flags & SCADA_FLAG_SUBSTITUTED));
}

// The write of 9.1 for one tag: value as stored, BAD with NOT_INIT, source
// time 0; a RESTORED tag is left alone. SUBSTITUTED describes the stored
// value and stays with it (review R1 of #157). SCADA_OK or the library's
// code.
int write_one_not_initialised(scada_ctx* ctx, std::uint32_t target,
                              int (*write)(scada_ctx*, std::uint32_t,
                                           const scada_value*)) noexcept {
    scada_value stored{};
    int code = scada_tag_read(ctx, target, &stored);
    if (code != SCADA_OK) {
        return code;
    }
    if ((stored.quality_flags & SCADA_FLAG_RESTORED) != 0) {
        return SCADA_OK;  // keeps its restored value until the device is read
    }
    if (stored.type == SCADA_TYPE_STRING) {
        std::array<char, SCADA_STRING_MAX> text{};
        std::size_t length = 0;
        code = scada_tag_read_string(ctx, target, text.data(), text.size(),
                                     &length, nullptr);
        if (code != SCADA_OK) {
            return code;
        }
        return scada_tag_write_string(ctx, target, text.data(), length,
                                      SCADA_QUALITY_BAD, kept_flags(stored), 0);
    }
    scada_value value{};
    value.type = stored.type;
    value.value = stored.value;
    value.quality = SCADA_QUALITY_BAD;
    value.quality_flags = kept_flags(stored);
    value.source_time_ns = 0;
    return write(ctx, target, &value);
}

}  // namespace

scada_value to_scada_value(const TagWrite& write) noexcept {
    scada_value out{};
    out.type = static_cast<std::uint8_t>(write.value.type);
    out.quality = static_cast<std::uint8_t>(write.quality);
    out.quality_flags = write.flags;
    out.source_time_ns = write.source_time_ns;
    switch (write.value.type) {
        case tag::TagType::BOOL:
            out.value = write.value.b ? 1U : 0U;
            break;
        case tag::TagType::INT64:
            out.value = std::bit_cast<std::uint64_t>(write.value.i);
            break;
        case tag::TagType::UINT64:
            out.value = write.value.u;
            break;
        case tag::TagType::FLOAT64:
            out.value = std::bit_cast<std::uint64_t>(write.value.f);
            break;
        case tag::TagType::STRING:
            break;  // written by text, never by value
    }
    return out;
}

TagValue from_scada_value(const scada_value& value,
                          std::span<const char> text) noexcept {
    switch (value.type) {
        case SCADA_TYPE_BOOL:
            return bool_value(value.value != 0);
        case SCADA_TYPE_INT64:
            return int64_value(std::bit_cast<std::int64_t>(value.value));
        case SCADA_TYPE_UINT64:
            return TagValue{.type = tag::TagType::UINT64, .u = value.value};
        case SCADA_TYPE_FLOAT64:
            return TagValue{.type = tag::TagType::FLOAT64,
                            .f = std::bit_cast<double>(value.value)};
        case SCADA_TYPE_STRING:
            return TagValue{.type = tag::TagType::STRING,
                            .text = std::string_view(text.data(), text.size())};
        default:
            return TagValue{};
    }
}

Status write_owner_not_initialised(scada_ctx* ctx, std::uint16_t owner,
                                   int (*write)(scada_ctx*, std::uint32_t,
                                                const scada_value*)) noexcept {
    scada_owner_info_t info{};
    if (scada_owner_info(ctx, owner, &info) != SCADA_OK || info.owned == 0) {
        return {StatusCode::INTERNAL, "the owner of the channel is not ours"};
    }
    for (std::uint32_t slot = 0; slot < info.tag_count; ++slot) {
        if (write_one_not_initialised(ctx, scada_tag_handle(owner, slot),
                                      write) != SCADA_OK) {
            return {StatusCode::INTERNAL, "a write of 9.1 was refused"};
        }
    }
    if (info.tag_count > 0) {
        // A refused notify is no reason to fail the start: the values are
        // written, and the consumers still wake within 100 ms (TD 8.4).
        (void)scada_tag_notify(ctx);
    }
    return {};
}

// A length fits its byte, and the entry stays as small as D-237 states.
constexpr std::size_t PENDING_TEXT_BYTES = 280;
static_assert(SCADA_STRING_MAX <= std::numeric_limits<std::uint8_t>::max());
static_assert(sizeof(PendingText) <= PENDING_TEXT_BYTES);

std::size_t pending_capacity(const CompiledChannel& channel) noexcept {
    std::size_t strings = 0;
    for (const CompiledDevice& device : channel.devices) {
        strings += static_cast<std::size_t>(std::count_if(
            device.points.begin(), device.points.end(), [](const auto& point) {
                return point.rules.tag_type == tag::TagType::STRING;
            }));
    }
    // Each STRING point has at most one pending write that is not a repeat
    // within a delivery, and a step makes at most one delivery, whose
    // repeats are fewer than its samples (D-237).
    return strings == 0 ? 0 : strings + delivery_capacity(channel);
}

PendingRoom pending_room(const CompiledChannel& channel, std::size_t handles) {
    PendingRoom room;
    const std::size_t texts = pending_capacity(channel);
    // A channel without a STRING point writes no pending write: it gets no
    // room at all, and its tree costs what it did before D-237.
    if (texts > 0) {
        room.texts.reserve(texts);
        room.last.assign(handles, NO_PENDING);
    }
    return room;
}

TagWriter::TagWriter(scada_ctx* ctx, PointHandles handles, std::size_t texts,
                     SystemTagHandles system)
    : ctx_(ctx), handles_(std::move(handles)), system_(ctx, std::move(system)) {
    if (texts > 0) {  // as pending_room
        pending_.reserve(texts);
        last_.assign(handles_.handles.size(), NO_PENDING);
    }
}

void TagWriter::rebind(PointHandles& handles, SystemTags& system,
                       PendingRoom& room) noexcept {
    std::swap(handles_, handles);
    std::swap(system_, system);
    // The writes pending now are of the old positions: the new index
    // knows none of them, and `notify` writes them by their handles.
    for (PendingText& text : pending_) {
        text.slot = NO_PENDING;
    }
    std::swap(last_, room.last);
    if (room.texts.capacity() > pending_.capacity()) {
        // Within the capacity: fewer than it, so nothing allocates.
        for (const PendingText& text : pending_) {
            room.texts.push_back(text);
        }
        pending_.clear();
        std::swap(pending_, room.texts);
    }
}

void TagWriter::delivery_begins() noexcept {
    ++delivery_;
    in_delivery_ = true;
}

TagReading TagWriter::panel(std::uint32_t device,
                            std::uint32_t output) noexcept {
    TagReading reading{};
    if (device >= handles_.panel_first.size()) {
        return reading;
    }
    const std::size_t first = handles_.panel_first[device];
    const std::size_t end = device + 1 < handles_.panel_first.size()
                                ? handles_.panel_first[device + 1]
                                : handles_.panels.size();
    if (output >= end - first) {
        return reading;
    }
    const std::uint32_t handle = handles_.panels[first + output];
    if (handle == SCADA_INVALID_HANDLE) {
        return reading;
    }
    reading.code = scada_tag_read(ctx_, handle, &reading.value);
    return reading;
}

void TagWriter::channel_link(ChannelLink link) noexcept {
    if (!system_.link(link)) {
        return;
    }
    written_ = true;
    if (link == ChannelLink::CONNECTING) {
        notify();
    }
}

void TagWriter::publish_system(ChannelEngine& engine,
                               const CompiledChannel& channel,
                               std::int64_t now_ns, bool all) noexcept {
    if (system_.publish(engine, channel, now_ns, all)) {
        written_ = true;
    }
}

void TagWriter::flush_system(ChannelEngine& engine,
                             const CompiledChannel& channel,
                             std::int64_t now_ns) noexcept {
    if (system_.flush(engine, channel, now_ns)) {
        written_ = true;
    }
}

void TagWriter::stopped_system(const CompiledChannel& channel) noexcept {
    if (system_.stopped(channel)) {
        written_ = true;
    }
}

void TagWriter::publish_idle(const CompiledChannel& channel) noexcept {
    if (system_.publish_idle(channel)) {
        written_ = true;
    }
}

std::optional<std::size_t> TagWriter::index(
    std::uint32_t device, std::uint32_t point) const noexcept {
    if (device >= handles_.first.size()) {
        return std::nullopt;
    }
    const std::size_t slot = handles_.first[device] + point;
    const std::size_t end = device + 1 < handles_.first.size()
                                ? handles_.first[device + 1]
                                : handles_.handles.size();
    if (slot >= end) {
        return std::nullopt;
    }
    return slot;
}

std::uint32_t TagWriter::handle(std::uint32_t device,
                                std::uint32_t point) const noexcept {
    const std::optional<std::size_t> slot = index(device, point);
    return slot ? handles_.handles[*slot] : SCADA_INVALID_HANDLE;
}

void TagWriter::write_point(std::uint32_t device, std::uint32_t point,
                            const ProcessedSample& sample) noexcept {
    const std::optional<std::size_t> slot = index(device, point);
    if (!slot) {
        return;
    }
    write_bits(*slot, sample);
    const std::uint32_t target = handles_.handles[*slot];
    if (!sample.write_tag || target == SCADA_INVALID_HANDLE) {
        return;  // a point without a tag (`tag: false`)
    }
    const TagWrite& write = sample.tag;
    if (write.value.type == tag::TagType::STRING) {
        PendingText& text = pending_of(*slot);
        text.handle = target;
        text.delivery = in_delivery_ ? delivery_ : 0;
        text.quality = static_cast<std::uint8_t>(write.quality);
        text.flags = write.flags;
        text.source_time_ns = write.source_time_ns;
        const std::size_t length =
            std::min(write.value.text.size(), text.text.size());
        text.length = static_cast<std::uint8_t>(length);
        std::copy_n(write.value.text.data(), length, text.text.data());
        return;
    }
    write_value(target, to_scada_value(write));
}

PendingText& TagWriter::pending_of(std::size_t slot) noexcept {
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
    if (last != NO_PENDING) {
        PendingText& found = pending_[last];
        if (!in_delivery_ || found.delivery != delivery_) {
            return found;
        }
    }
    if (pending_.size() == pending_.capacity()) {
        // pending_capacity bounds every step: the writer was made, or
        // rebound, for another channel than the engine's.
        panic("more pending STRING writes than pending_capacity");
    }
    last = static_cast<std::uint32_t>(pending_.size());
    PendingText& text = pending_.emplace_back();
    text.slot = static_cast<std::uint32_t>(slot);
    return text;
}

void TagWriter::write_bits(std::size_t point,
                           const ProcessedSample& sample) noexcept {
    if (sample.bit_count == 0 || point >= handles_.bit_first.size()) {
        return;
    }
    const std::size_t first = handles_.bit_first[point];
    const std::size_t end = point + 1 < handles_.bit_first.size()
                                ? handles_.bit_first[point + 1]
                                : handles_.bits.size();
    for (std::size_t bit = 0; bit < sample.bit_count && first + bit < end;
         ++bit) {
        const std::uint32_t target = handles_.bits[first + bit];
        if (target == SCADA_INVALID_HANDLE) {
            continue;
        }
        TagWrite write = sample.tag;
        write.value = bool_value(((sample.bit_values >> bit) & 1U) != 0);
        write_value(target, to_scada_value(write));
    }
}

void TagWriter::write_value(std::uint32_t target,
                            const scada_value& value) noexcept {
    if (scada_tag_write(ctx_, target, &value) == SCADA_OK) {
        written_ = true;
    } else {
        ++refused_;
    }
}

namespace {

// The engine as the target of TagWriter::seed.
class EngineSeeds final : public PointSeeds {
public:
    explicit EngineSeeds(ChannelEngine& engine) noexcept : engine_(engine) {}
    EngineSeeds(const EngineSeeds&) = delete;
    EngineSeeds& operator=(const EngineSeeds&) = delete;
    EngineSeeds(EngineSeeds&&) = delete;
    EngineSeeds& operator=(EngineSeeds&&) = delete;
    ~EngineSeeds() override = default;

    void seed_point(std::uint32_t device, std::uint32_t point,
                    const TagValue& stored,
                    bool substituted) noexcept override {
        engine_.seed_point(device, point, stored, substituted);
    }

private:
    ChannelEngine& engine_;
};

}  // namespace

void TagWriter::seed(ChannelEngine& engine,
                     const CompiledChannel& channel) noexcept {
    EngineSeeds seeds(engine);
    seed(seeds, channel);
}

void TagWriter::seed(PointSeeds& seeds,
                     const CompiledChannel& channel) noexcept {
    for (std::uint32_t device = 0; device < channel.devices.size(); ++device) {
        const CompiledDevice& compiled = channel.devices[device];
        for (std::uint32_t point = 0; point < compiled.points.size(); ++point) {
            const std::uint32_t target = handle(device, point);
            if (target == SCADA_INVALID_HANDLE) {
                continue;
            }
            scada_value stored{};
            std::array<char, SCADA_STRING_MAX> text{};
            std::size_t length = 0;
            if (scada_tag_read(ctx_, target, &stored) != SCADA_OK ||
                (stored.type == SCADA_TYPE_STRING &&
                 scada_tag_read_string(ctx_, target, text.data(), text.size(),
                                       &length, nullptr) != SCADA_OK)) {
                ++refused_;
                continue;  // no stored value: the point starts from 0
            }
            seeds.seed_point(
                device, point,
                from_scada_value(stored, std::span(text).first(length)),
                (stored.quality_flags & SCADA_FLAG_SUBSTITUTED) != 0);
        }
    }
}

void TagWriter::notify() noexcept {
    for (const PendingText& text : pending_) {
        if (text.slot != NO_PENDING) {
            last_[text.slot] = NO_PENDING;
        }
        if (scada_tag_write_string(ctx_, text.handle, text.text.data(),
                                   text.length, text.quality, text.flags,
                                   text.source_time_ns) == SCADA_OK) {
            written_ = true;
        } else {
            ++refused_;
        }
    }
    pending_.clear();  // keeps its capacity
    if (!written_) {
        return;
    }
    written_ = false;
    if (scada_tag_notify(ctx_) != SCADA_OK) {
        ++refused_;  // the consumers still wake within 100 ms (TD 8.4)
    }
}

}  // namespace scada::driver::detail
