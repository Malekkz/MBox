#ifndef SCADA_DRIVER_SRC_TAG_WRITER_H
#define SCADA_DRIVER_SRC_TAG_WRITER_H

// The TagSink of a channel worker over the tag library (driver.h, D-142):
// each point's resolved handle, written on the worker's own thread, which
// owns the channel's tags (DI 2.4, CS 12.3), the writes of 9.1, and the
// system tags of the channel and its devices (11.1, D-146).

#include "pending_texts.h"
#include "scada/common/large_allocator.h"
#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/diagnostics.h"
#include "scada/driver/failure.h"
#include "scada/driver/protocol.h"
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
    // Large containers (D-240).
    LargeVector<std::uint32_t> handles;
    std::vector<std::size_t> first;  // one per device of the channel
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them where a designated initializer leaves the member out
    LargeVector<std::uint32_t> bits{};
    LargeVector<std::size_t> bit_first{};
    // The panel input of each output whose area blocks AUTO, by device and
    // output (SCADA_INVALID_HANDLE otherwise, or when the tag set has no
    // such tag): the worker's check 6 at an AUTO order's first byte
    // (8.2 check 11, R-21).
    LargeVector<std::uint32_t> panels{};
    std::vector<std::size_t> panel_first{};  // one per device of the channel
    // A local channel's `<output>.failsafe` (CS 12.5), one per entry of
    // `panels`: SCADA_INVALID_HANDLE for an output with no fail-safe action.
    // Empty for a protocol channel.
    std::vector<std::uint32_t> fail_safes{};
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

class TagWriter final : public TagSink {
public:
    // `ctx` is borrowed and outlives the writer; it must only ever be used
    // for these tags from the thread that calls the writer. `room` is the
    // channel's pending_room, taken over. `system` holds the channel's
    // system tags.
    TagWriter(scada_ctx* ctx, PointHandles handles, PendingRoom room,
              SystemTagHandles system);

    // Writes the point's own tag, then one BOOL tag per bit of the sample
    // (CS 5.4) with the quality, flags and time of the point's value, a
    // point with `tag: false` too. A STRING value goes to a pending write,
    // which `notify` writes: within one delivery, each sample of a point
    // gets its own, in order, so that a consumer sees every change (#293);
    // any other write replaces the tag's last pending one. The text is
    // copied into the arena for a VALUE sample of a delivery (D-238);
    // otherwise it is viewed where the sample has it, the engine's text of
    // the point, which stays as it is until the point is processed again.
    // A point without a tag is skipped; a write the library refuses is
    // counted, never retried. More pending writes than pending_capacity,
    // or more bytes than the arena, is a broken invariant: the process ends
    // (scada::panic).
    SCADA_RT void write_point(std::uint32_t device, std::uint32_t point,
                              const ProcessedSample& sample) noexcept override;

    // The samples of one delivery follow (D-237).
    SCADA_RT void delivery_begins() noexcept override {
        texts_.delivery_begins();
    }
    SCADA_RT void delivery_ends() noexcept override { texts_.delivery_ends(); }

    // Before a STRING sample of the delivery is processed (D-238): when it
    // changes the point's text (`text_bytes` is not NO_TEXT) and the
    // point's last pending write of this delivery views that text, the
    // view is copied into the arena first.
    SCADA_RT void sample_begins(std::uint32_t device, std::uint32_t point,
                                std::size_t text_bytes) noexcept override;

    // `sys.dev.<device>.state`: for a protocol channel written by
    // `publish_system` after the step that changed it (D-146); for a local
    // channel, once `write_states_at_once` was called, written here at once,
    // so that the scan orders it against the order link (D-344).
    SCADA_RT void device_state(std::uint32_t device,
                               DeviceStatus state) noexcept override;

    // `<output>.failsafe` of a local output (8.13.3), at once; an output
    // without the tag is skipped.
    SCADA_RT void fail_safe_state(std::uint32_t device, std::uint32_t output,
                                  std::int64_t state) noexcept override;

    // Before the scan engine is built on this writer: `device_state` writes
    // the tag at once (#518, D-344). The scan thread.
    void write_states_at_once() noexcept { states_at_once_ = true; }

    // The system tags of a local channel (SystemTags::publish_local). The
    // scan thread, inside its cycle.
    SCADA_RT void publish_local(LocalChannel& local,
                                const CompiledChannel& channel,
                                std::int64_t now_ns, bool all,
                                bool counters_now) noexcept;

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
    // The same for one disabled device of a channel that runs
    // (SystemTags::publish_idle_device).
    void publish_idle_device(const CompiledChannel& channel,
                             std::size_t device) noexcept;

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

    // Writes the pending STRING values without the notify, which the
    // cycle's `notify` gives (D-238): before a hand-over, while the old
    // engine, whose texts they view, is still alive. Not real-time.
    void write_pending() noexcept;

    // Whether anything was written since the last notify or call of this,
    // and forgets it: for a writer whose wake is not `notify` (the scan
    // thread's wake-only form, D-331).
    [[nodiscard]] bool take_written() noexcept {
        const bool wrote = written_;
        written_ = false;
        return wrote;
    }

    // A STRING write waits for write_pending (for a test hook, D-238).
    [[nodiscard]] bool has_pending() const noexcept { return !texts_.empty(); }

    // At a reload (D-218): the handles of the new configuration's points
    // and its system tags, by the new positions, swapped in; the old ones
    // are left in `handles` and `system` for the main thread to free.
    // `room` is pending_room of the new configuration, swapped in; the old
    // room goes back to be freed. No write may be pending (write_pending
    // first, D-238): one is a broken invariant, and the process ends.
    // Allocates and frees nothing. The worker's thread.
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
    // The index of the output in `panels` and `fail_safes`, or nothing.
    SCADA_RT [[nodiscard]] std::optional<std::size_t> output_index(
        std::uint32_t device, std::uint32_t output) const noexcept;
    SCADA_RT void write_bits(std::size_t point,
                             const ProcessedSample& sample) noexcept;
    SCADA_RT void write_value(std::uint32_t target,
                              const scada_value& value) noexcept;

    scada_ctx* ctx_;
    PointHandles handles_;
    PendingTexts texts_;  // the pending STRING writes (D-237, D-238)
    SystemTags system_;
    bool written_ = false;
    bool states_at_once_ = false;
    std::uint64_t refused_ = 0;
};

// Check 6 again for an AUTO order of `device`'s output `output`, right
// before its first byte (8.2 check 11, R-21): true when the area does not
// block AUTO, or its panel input, read now through `tags`, allows it. Fails
// closed, an index out of range or a panel tag not found included. The
// writer's thread.
SCADA_RT [[nodiscard]] bool auto_allowed_now(const CompiledChannel& channel,
                                             TagWriter& tags,
                                             std::uint32_t device,
                                             std::uint32_t output) noexcept;

// The value of `write` as the tag library takes it, for every type but
// STRING.
[[nodiscard]] scada_value to_scada_value(const TagWrite& write) noexcept;

// The value a library read gave, as a TagValue of its type; a STRING's
// text is `text`, which must outlive the result.
[[nodiscard]] TagValue from_scada_value(const scada_value& value,
                                        std::span<const char> text) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_TAG_WRITER_H
