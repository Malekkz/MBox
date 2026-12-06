#ifndef SCADA_DRIVER_SRC_TAG_WRITER_H
#define SCADA_DRIVER_SRC_TAG_WRITER_H

// The TagSink of a channel worker over the tag library (driver.h, D-142):
// each point's resolved handle, written on the worker's own thread, which
// owns the channel's tags (DI 2.4, CS 12.3), the writes of 9.1, and the
// system tags of the channel and its devices (11.1, D-146).

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "system_tags.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver::detail {

// The handles of a channel's points: `handles[first[device] + point]`;
// SCADA_INVALID_HANDLE for a point without a tag (`tag: false`). The tags of
// a point's bits (CS 5.4, `<device>.<name>`) are `bits[bit_first[i]]` and
// on, one per bit rule in its order, where `i = first[device] + point`;
// `bit_first` is empty or has one entry per handle.
struct PointHandles {
    std::vector<std::uint32_t> handles;
    std::vector<std::size_t> first;  // one per device of the channel
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    std::vector<std::uint32_t> bits{};
    std::vector<std::size_t> bit_first{};
    // The panel input of each output whose area blocks AUTO, by device and
    // output (SCADA_INVALID_HANDLE otherwise, or when the tag set has no
    // such tag): the worker's check 6 at an AUTO order's first byte
    // (8.2 check 11, R-21).
    std::vector<std::uint32_t> panels{};
    std::vector<std::size_t> panel_first{};  // one per device of the channel
    // NOLINTEND(readability-redundant-member-init)
};

// What TagWriter::seed hands each point's stored value to: the channel
// engine, or a test's recorder.
class PointSeeds {
public:
    PointSeeds() = default;
    PointSeeds(const PointSeeds&) = delete;
    PointSeeds& operator=(const PointSeeds&) = delete;
    PointSeeds(PointSeeds&&) = delete;
    PointSeeds& operator=(PointSeeds&&) = delete;
    virtual ~PointSeeds() = default;

    // As ChannelEngine::seed_point: `stored` is the value point `point` of
    // `device` holds; `substituted`, that it carries SUBSTITUTED.
    virtual void seed_point(std::uint32_t device, std::uint32_t point,
                            const TagValue& stored,
                            bool substituted) noexcept = 0;
};

// 9.1, by owner slot: every tag of owner `owner` is written with its value
// as stored, BAD with NOT_INIT and source time 0, except a tag still marked
// RESTORED from a retain file, which keeps its value and quality until the
// device is read; then one notify. It runs on the owner's thread before
// anything else, so it covers tags no point names and needs no name
// resolved (review M6). INTERNAL when the library refuses a read or a
// write: the start fails (review M9). `write` writes a value that is not a
// string: the library's `scada_tag_write`, or a test's that refuses one
// (DriverSettings::system_write). Not real-time.
[[nodiscard]] Status write_owner_not_initialised(
    scada_ctx* ctx, std::uint16_t owner,
    int (*write)(scada_ctx*, std::uint32_t,
                 const scada_value*) = &scada_tag_write) noexcept;

// No pending write: an entry of PendingRoom::last.
constexpr std::uint32_t NO_PENDING = UINT32_MAX;

// A STRING write that waits for TagWriter::notify, since
// `scada_tag_write_string` is not real-time. 280 bytes: one is reserved
// for each sample of a channel's largest delivery (pending_capacity), so
// its fields are packed.
struct PendingText {
    std::int64_t source_time_ns = 0;
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    // The point's index in the writer's handles, NO_PENDING once a rebind
    // has given the handles new positions.
    std::uint32_t slot = NO_PENDING;
    // The delivery that wrote it (TagWriter::delivery_begins), 0 for a
    // write outside one. Wraps after 2^32 deliveries, long after the
    // write is gone: `notify` empties the pending writes at every step.
    std::uint32_t delivery = 0;
    std::uint16_t flags = 0;
    std::uint8_t quality = 0;
    std::uint8_t length = 0;  // at most SCADA_STRING_MAX
    std::array<char, SCADA_STRING_MAX> text{};
};

// The pending STRING writes a tag writer of `channel` can hold in one step:
// one per STRING point, and, with any, one more per sample of the
// channel's largest delivery (delivery_capacity), for the repeats of a
// point within it (#293, D-237).
[[nodiscard]] std::size_t pending_capacity(
    const CompiledChannel& channel) noexcept;

// The room of a tag writer's pending STRING writes: `texts` empty with the
// capacity of pending_capacity, and `last`, for each point handle, its
// last pending write in `texts` or NO_PENDING, so that a write finds it
// at once (D-237).
struct PendingRoom {
    std::vector<PendingText> texts;
    std::vector<std::uint32_t> last;
};

// The room for `channel`, whose writer has `handles` point handles; none
// for a channel without a STRING point. Allocates: a std::bad_alloc goes
// to the caller.
[[nodiscard]] PendingRoom pending_room(const CompiledChannel& channel,
                                       std::size_t handles);

class TagWriter final : public TagSink {
public:
    // `ctx` is borrowed and outlives the writer; it must only ever be used
    // for these tags from the thread that calls the writer. Room for
    // `texts` pending STRING writes, pending_capacity of the channel, is
    // allocated here. `system` holds the channel's system tags.
    TagWriter(scada_ctx* ctx, PointHandles handles, std::size_t texts,
              SystemTagHandles system);

    // Writes the point's own tag, then one BOOL tag per bit of the sample
    // (CS 5.4) with the quality, flags and time of the point's value, a
    // point with `tag: false` too. A STRING value is copied into a pending
    // write, which `notify` writes: within one delivery, each sample of a
    // point gets its own, in order, so that a consumer sees every change
    // (#293); any other write replaces the tag's last pending one. A point
    // without a tag is skipped; a write the library refuses is counted,
    // never retried. Room for more pending writes than pending_capacity
    // allows is a broken invariant: the process ends (scada::panic).
    SCADA_RT void write_point(std::uint32_t device, std::uint32_t point,
                              const ProcessedSample& sample) noexcept override;

    // The samples of one delivery follow (D-237).
    SCADA_RT void delivery_begins() noexcept override;
    SCADA_RT void delivery_ends() noexcept override { in_delivery_ = false; }

    // `sys.dev.<device>.state` is written by `publish_system` after the
    // step that changed it (D-146).
    SCADA_RT void device_state(std::uint32_t /*device*/,
                               DeviceStatus /*state*/) noexcept override {}

    // `sys.drv.<channel>.state` at once; CONNECTING also wakes the readers
    // at once, since the connect that follows blocks the worker up to its
    // `connect_timeout` (D-146). Not real-time: the notify is a system call.
    void channel_link(ChannelLink link) noexcept override;

    // The system tags of the channel and its devices (SystemTags::publish).
    void publish_system(ChannelEngine& engine, const CompiledChannel& channel,
                        std::int64_t now_ns, bool all) noexcept;

    // The states after the stop (SystemTags::stopped).
    void stopped_system(const CompiledChannel& channel) noexcept;

    // The last values of the counters, at the stop (SystemTags::flush).
    void flush_system(ChannelEngine& engine, const CompiledChannel& channel,
                      std::int64_t now_ns) noexcept;

    // The system tags of a channel that has no engine, a disabled one
    // (SystemTags::publish_idle).
    void publish_idle(const CompiledChannel& channel) noexcept;

    // When `publish_system` next writes the counters.
    [[nodiscard]] std::int64_t system_due_ns() const noexcept {
        return system_.next_due_ns();
    }

    // Gives `engine` the value each point's tag holds now, after 9.1, as
    // its last value (review M4). Not real-time.
    void seed(ChannelEngine& engine, const CompiledChannel& channel) noexcept;
    // The same, into `seeds` (for the tests).
    void seed(PointSeeds& seeds, const CompiledChannel& channel) noexcept;

    // Writes the pending STRING values, then wakes the consumers once if
    // anything was written since the last call: one `scada_tag_notify` per
    // delivery (reference 5.3). A notify the library refuses is counted
    // with the refused writes. Not real-time.
    void notify() noexcept;

    // At a reload (D-218): the handles of the new configuration's points
    // and its system tags, by the new positions, swapped in; the old ones
    // are left in `handles` and `system` for the main thread to free.
    // `room` is pending_room of the new configuration: its `last` is
    // swapped in, and its `texts` too when it holds more than the
    // writer's, the writes pending now moved into it (D-237); what is
    // left in `room` goes back to be freed. Allocates and frees nothing.
    // The worker's thread.
    SCADA_RT void rebind(PointHandles& handles, SystemTags& system,
                         PendingRoom& room) noexcept;

    // Reads the panel input of `device`'s output `output` now. Not found
    // (no handle, or an index out of range) when it has none: check 6 then
    // fails closed.
    SCADA_RT [[nodiscard]] TagReading panel(std::uint32_t device,
                                            std::uint32_t output) noexcept;

    // Writes and notifies the library refused since the writer was made,
    // the system tags' included.
    [[nodiscard]] std::uint64_t refused() const noexcept {
        return refused_ + system_.refused();
    }

private:
    // The index of the point in `handles_`, or nothing.
    [[nodiscard]] std::optional<std::size_t> index(
        std::uint32_t device, std::uint32_t point) const noexcept;
    [[nodiscard]] std::uint32_t handle(std::uint32_t device,
                                       std::uint32_t point) const noexcept;
    SCADA_RT void write_bits(std::size_t point,
                             const ProcessedSample& sample) noexcept;
    SCADA_RT void write_value(std::uint32_t target,
                              const scada_value& value) noexcept;

    // The pending write the STRING sample of the point at `slot` goes to
    // (write_point).
    SCADA_RT [[nodiscard]] PendingText& pending_of(std::size_t slot) noexcept;

    scada_ctx* ctx_;
    PointHandles handles_;
    std::vector<PendingText> pending_;  // capacity: pending_capacity
    std::vector<std::uint32_t> last_;   // PendingRoom::last
    SystemTags system_;
    std::uint32_t delivery_ = 0;  // the last delivery's number
    bool in_delivery_ = false;
    bool written_ = false;
    std::uint64_t refused_ = 0;
};

// The value of `write` as the tag library takes it, for every type but
// STRING.
[[nodiscard]] scada_value to_scada_value(const TagWrite& write) noexcept;

// The value a library read gave, as a TagValue of its type; a STRING's
// text is `text`, which must outlive the result.
[[nodiscard]] TagValue from_scada_value(const scada_value& value,
                                        std::span<const char> text) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_TAG_WRITER_H
