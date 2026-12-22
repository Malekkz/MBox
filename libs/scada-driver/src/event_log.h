#ifndef SCADA_DRIVER_SRC_EVENT_LOG_H
#define SCADA_DRIVER_SRC_EVENT_LOG_H

// A worker's log of its devices' and its channel's events (driver interface
// contract 11.3; decisions D-147, D-148, D-314): the records go into the
// worker's own LogQueue, limited per kind and key by EventLimit, and within
// the channel's budget of records per period, which the driver shares out
// of PROCESS_RECORDS_PER_PERIOD (D-314).
//
// Worker thread only. Nothing after the constructor allocates, locks or
// makes a system call. A record the full queue refuses is put back, so
// that it goes later or the next summary carries it (PR 182 M2); the queue
// counts the refused record itself in its drops.

#include "event_limit.h"
#include "log_limit.h"
#include "scada/common/large_allocator.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace scada::driver::detail {

// The REASON of an identity mismatch's record (D-147, ruling item 3).
[[nodiscard]] std::string_view reason_text(std::uint8_t reason) noexcept;

// The REASON of a connection's lost or closed record (D-149).
[[nodiscard]] std::string_view close_reason_text(CloseReason reason) noexcept;

// The ERRNO of `driver-serial-rs485` for a failed TIOCGRS485 request:
// "NAME: text" from a fixed table of the likely errnos (ENOTTY, EINVAL,
// EIO, ENODEV, ENXIO, EPERM, EACCES, EBADF); empty for any other, which
// the record gives as "errno <n>" (DI 0.27).
[[nodiscard]] std::string_view rs485_errno_name(int error) noexcept;

// The device, channel and exception records a driver process may log per
// period, all its channels together (11.3; DI 0.30, D-314). Not a
// configuration key.
inline constexpr std::size_t PROCESS_RECORDS_PER_PERIOD = 750;

// A channel's share of it when the process has `channels` channels: at
// least one record per period (D-314).
[[nodiscard]] constexpr std::size_t channel_record_budget(
    std::size_t channels) noexcept {
    return std::max<std::size_t>(
        1, PROCESS_RECORDS_PER_PERIOD / std::max<std::size_t>(channels, 1));
}

// How a record that waited says so: the wall times of the first and the
// latest event it stands for (D-314).
struct RecordTiming {
    bool held = false;
    std::uint64_t count = 0;
    std::int64_t first_ns = 0;
    std::int64_t last_ns = 0;
};

// The name the stop's record gives a kind of record (an EventLog kind; the
// exception slots one kind), as its message writes it (D-314).
[[nodiscard]] std::string_view held_kind_name(std::size_t kind) noexcept;

// The message of `driver-held-at-stop` into `out`: "records held at the "
// `reason` ("stop" or "reload"), ": " and `names`; names that do not fit
// are counted as ", and <n> more", never cut in half (D-314). Returns its
// length.
std::size_t held_kinds_text(std::string_view reason,
                            std::span<const std::string_view> names,
                            std::span<char> out) noexcept;

// A protocol's names of its address spaces 0 to COUNT - 1
// (`FrameProtocol::space_name`, D-322), read once at set-up so that a
// record names its table without calling the protocol. One per driver,
// shared by its channels' logs: a log holds only a pointer, as a
// generation change keeps two logs per channel (section 15).
class SpaceNames {
public:
    static constexpr std::size_t COUNT = 16;

    // No space named.
    SpaceNames() noexcept = default;
    // The names `protocol` gives. Not real-time: calls the protocol.
    explicit SpaceNames(const FrameProtocol& protocol) noexcept;

    // The name of `space`; empty for a space past COUNT or one the protocol
    // does not name.
    SCADA_RT [[nodiscard]] std::string_view of(
        std::uint32_t space) const noexcept;

private:
    std::array<std::string_view, COUNT> names_{};
};

class EventLog {
public:
    // The log of `channel`'s devices into `queue`; a null queue logs
    // nothing. At most `budget` records go per period of `period_ns`.
    // `names`, when given, names the address spaces of the records that
    // name a range (D-322). `channel` and `names` must outlive it. May throw
    // std::bad_alloc.
    EventLog(const CompiledChannel& channel, std::shared_ptr<LogQueue> queue,
             std::int64_t period_ns = LOG_LIMIT_PERIOD_NS,
             std::size_t budget = PROCESS_RECORDS_PER_PERIOD,
             const SpaceNames* names = nullptr);

    // The channel's budget from now on, the current window's records
    // counted against it (D-314). At least 1.
    SCADA_RT void set_budget(std::size_t budget) noexcept;

    // Takes over the current window of `from`, the log this one replaces at
    // a reload, so that a reload never starts a fresh window (D-314).
    SCADA_RT void carry_window(const EventLog& from) noexcept;

    // The events of `kind` of device `device` that the engine noted since
    // the last take: a first record, which goes when the budget has room,
    // or held for the period's summary. `now_ns` is the monotonic clock,
    // `wall_ns` the step's wall time.
    SCADA_RT void add(std::size_t device, DeviceEvent kind,
                      const EventRecord& events, std::int64_t now_ns,
                      std::int64_t wall_ns) noexcept;

    // The same for the channel's connection events of `kind` (D-149),
    // limited per kind for the channel. `port` is the serial port's path
    // for SERIAL_OPENED (`ChannelEngine::serial_port`), kept whole up to
    // SERIAL_PATH_MAX_BYTES.
    SCADA_RT void add_channel(ChannelEvent kind, const EventRecord& events,
                              std::int64_t now_ns, std::int64_t wall_ns,
                              std::string_view port = {}) noexcept;

    // The answers of `device` with a protocol code (`counted`, taken from the
    // engine), limited per device and exception slot (11.3; DI 0.28, D-306).
    SCADA_RT void add_exceptions(std::size_t device,
                                 const ExceptionCount& counted,
                                 std::int64_t now_ns,
                                 std::int64_t wall_ns) noexcept;

    // Logs the waiting first records and the due summaries the budget and
    // the queue have room for, the two classes in turn (D-314); the rest
    // wait. Without room, nothing is scanned.
    SCADA_RT void due(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // At the stop: every held count, first records and summaries, goes as
    // one `driver-held-at-stop` record for the channel, outside the budget
    // (D-314), after a reload's record that still waits. True when they
    // went or nothing was held. False when the queue
    // is full: the caller waits for room and calls it again. With `last`,
    // it goes room or not: a full queue drops it and counts it in its
    // drops. Takes no time of its own: the wait is the caller's, so this
    // too is SCADA_RT.
    SCADA_RT bool flush(std::int64_t wall_ns, bool last) noexcept;

    // At a live reload, for the new configuration's log: what `old`, the
    // log it replaces, still holds becomes this log's one
    // `driver-held-at-stop` record with REASON `reload`, added to one that
    // still waits from an earlier reload. It goes outside the budget, at
    // once when the queue has room, else at the next call that finds room
    // (`add`, `due`), or at the stop, which waits for room for it: a full
    // queue never drops it while the driver runs (D-314). `old` holds
    // nothing after.
    SCADA_RT void take_reload_fold(EventLog& old,
                                   std::int64_t wall_ns) noexcept;

    // The limit's scans so far, for the tests of the cheap path (D-314).
    [[nodiscard]] std::uint64_t scans() const noexcept {
        return limit_.scans();
    }

private:
    // The two classes of record (D-314).
    enum Class : std::uint8_t { FIRSTS = 0, SUMMARIES = 1 };

    // An event's details kept while its first record waits (D-314): the
    // latest, which the record gives when it goes.
    struct Detail {
        WriteEcho echo{};
        std::optional<std::uint32_t> received_unit;
        std::uint32_t check = 0;
        std::uint32_t expected_unit = 0;
        std::uint8_t reason = 0;
        bool has_details = false;
    };
    // The text of an identity mismatch's VALUE or a match's IDENTITY.
    struct Text {
        std::array<char, TAG_STRING_MAX_BYTES> text{};
        std::size_t length = 0;
    };

    // Starts the next window when the current one has ended.
    SCADA_RT void renew(std::int64_t now_ns) noexcept;
    // True if a record of `which` may go now, the budget having room: the
    // class's share not used, or the other class with nothing waiting.
    SCADA_RT [[nodiscard]] bool may_send(Class which,
                                         bool other_waits) const noexcept;
    // Logs what the budget lets go; `fresh` names a first record admitted
    // in this call, which goes as not held.
    SCADA_RT void drain(std::int64_t now_ns, std::int64_t wall_ns,
                        std::optional<std::size_t> fresh_kind = std::nullopt,
                        std::size_t fresh_key = 0) noexcept;
    // Logs `events`; false if the queue refused it.
    SCADA_RT bool send(const HeldEvents& events, bool held,
                       std::int64_t wall_ns) noexcept;

    SCADA_RT void keep_details(std::size_t key, std::size_t kind,
                               const EventRecord& events) noexcept;
    // The record of `kind` and `key` with the details kept for it.
    SCADA_RT void load_details(std::size_t key, std::size_t kind,
                               EventRecord& out) const noexcept;

    // The record of limit kind `kind` (a DeviceEvent, or DEVICE_EVENTS
    // plus a ChannelEvent, or an exception slot after them) and key `key`
    // (a device, or the channel's slot). False if the queue refused it.
    SCADA_RT bool push(std::size_t kind, std::size_t key,
                       const EventRecord& events, bool details,
                       const RecordTiming& timing,
                       std::int64_t wall_ns) noexcept;
    SCADA_RT bool push_device(std::size_t device, DeviceEvent kind,
                              const EventRecord& events, bool details,
                              const RecordTiming& timing,
                              std::int64_t wall_ns) noexcept;
    SCADA_RT bool push_channel(ChannelEvent kind, const EventRecord& events,
                               bool details, const RecordTiming& timing,
                               std::int64_t wall_ns) noexcept;
    // `driver-write-echo-mismatch` of the device named `name` (DI 0.20,
    // D-285): the last mismatch's sent and echoed fields when `details`.
    SCADA_RT bool push_echo_mismatch(std::string_view name,
                                     const EventRecord& events, bool details,
                                     const RecordTiming& timing,
                                     std::int64_t wall_ns) noexcept;
    // `driver-stale-frame` of the device named `name` (DI 0.26): the last
    // dropped frame's expected and received unit ids when `details`.
    SCADA_RT bool push_stale_frame(std::string_view name,
                                   const EventRecord& events, bool details,
                                   const RecordTiming& timing,
                                   std::int64_t wall_ns) noexcept;
    // `driver-side-effect-lost` of the device named `name` (DI 0.33,
    // D-322): the last lost read's TABLE (when the protocol names its
    // space), FIRST and LAST when `details`.
    SCADA_RT bool push_side_effect_lost(std::string_view name,
                                        const EventRecord& events, bool details,
                                        const RecordTiming& timing,
                                        std::int64_t wall_ns) noexcept;
    // `driver-device-exception` (DI 0.28) of `device`: `count` answers of
    // exception slot `slot`.
    SCADA_RT bool push_exceptions(std::size_t device, std::size_t slot,
                                  std::uint64_t count,
                                  const RecordTiming& timing,
                                  std::int64_t wall_ns) noexcept;
    // `driver-serial-rs485` (DI 0.27): the RS-485 settings of `events`,
    // the port of the latest open, and their COUNT of opens; a held
    // record's times in its message, its eight fields being taken.
    SCADA_RT bool push_serial_rs485(const EventRecord& events,
                                    const RecordTiming& timing,
                                    std::int64_t wall_ns) noexcept;

    // The counts of one `driver-held-at-stop` record.
    struct Fold {
        bool pending = false;
        std::uint64_t count = 0;
        std::uint64_t exceptions = 0;
        std::size_t records = 0;
        std::size_t devices = 0;
        std::size_t kinds = 0;
    };
    // Per kind of record (the exception slots one kind), whether a fold
    // counts it.
    using FoldKinds =
        std::array<std::uint8_t, DEVICE_EVENTS + CHANNEL_EVENTS + 1>;

    // Takes every held count into the stop's one record, `fold_`; `first`
    // is the one already taken.
    SCADA_RT void fold(const HeldEvents& first) noexcept;
    // A fold's record, `driver-held-at-stop`, with REASON `reason`. False if
    // the queue refused it.
    SCADA_RT bool push_fold(const Fold& counts, const FoldKinds& kinds,
                            std::string_view reason,
                            std::int64_t wall_ns) noexcept;
    // The waiting reload record, when the queue has room (or with `last`,
    // room or not). True when none waits after.
    SCADA_RT bool send_reload_fold(std::int64_t wall_ns, bool last) noexcept;

    const CompiledChannel* channel_;
    std::shared_ptr<LogQueue> queue_;
    EventLimit limit_;
    // The latest open of the channel's serial port: the one record whose
    // summary carries fields, the latest open's (11.3; 0.27). One record
    // per channel, fixed.
    EventRecord latest_open_{};
    // Its port's path, whole: a field holds LOG_MAX_VALUE_BYTES, so a
    // longer one is named in the message too (D-15, D-207 S1).
    std::array<char, SERIAL_PATH_MAX_BYTES> port_{};
    std::size_t port_length_ = 0;
    // Per device, the latest code of exception slot 0 (a code outside 01
    // to 0B), which its record and summary name (D-306). Fixed size.
    // The containers per device are large ones (D-240).
    LargeVector<std::uint16_t> other_codes_;
    // The details kept per device and kind that has them, and per channel
    // kind; the texts per device of a mismatch and a match. Fixed size.
    LargeVector<Detail> details_;
    LargeVector<Text> texts_;

    // The channel's budget and its current window (D-314).
    std::int64_t period_ns_;
    std::size_t budget_;
    std::int64_t window_until_ns_ = std::numeric_limits<std::int64_t>::min();
    std::size_t logged_ = 0;                 // records in the window
    std::array<std::size_t, 2> used_{0, 0};  // of each class
    // At a budget of 1, the class whose turn the window is; the turn moves
    // at every window.
    Class turn_ = SUMMARIES;

    // The stop's one record, while it waits for room in the queue.
    Fold fold_;
    LargeVector<std::uint8_t> folded_;  // per device, fixed size
    // The range of each device's latest lost side-effect read, kept while
    // its first record waits (D-322). Its own slot, no larger than the
    // range, not a Detail slot: a generation change keeps two logs, and
    // their size per device counts towards the change's peak (section 15).
    struct KeptLoss {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        std::uint32_t space = 0;
        bool has_details = false;
    };
    static_assert(sizeof(KeptLoss) <= sizeof(LostRange));
    LargeVector<KeptLoss> lost_;
    // The protocol's names of its address spaces, borrowed; none: no
    // record names a table (D-322).
    const SpaceNames* names_;
    FoldKinds folded_kinds_{};
    // A reload's record, from the log this one replaced, while it waits
    // for room (D-314).
    Fold reload_fold_;
    FoldKinds reload_kinds_{};
};

// A reload's hand-over of the log (`Worker::adopt`): `offered`, the new
// configuration's log, takes `current`'s window over and the two are
// swapped, so that a reload never starts a fresh window (D-314). The old
// log goes back in `offered`. Nothing when nothing is offered.
SCADA_RT void swap_in_log(std::optional<EventLog>& current,
                          std::optional<EventLog>& offered,
                          std::int64_t wall_ns) noexcept;

// A worker's stop (PR 182 M2): flushes `log` while its queue has room,
// calling `wait` between tries while it is full, at most `waits` times; then
// a last flush, which drops and counts what is still held, so that every
// held count reaches `log_dropped` as a drop if not as a record. `wall_ns`
// is the records' time. Not real-time: `wait` waits.
void flush_at_stop(EventLog& log, std::int64_t wall_ns, int waits,
                   const std::function<void()>& wait) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_EVENT_LOG_H
