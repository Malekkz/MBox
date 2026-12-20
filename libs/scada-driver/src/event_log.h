#ifndef SCADA_DRIVER_SRC_EVENT_LOG_H
#define SCADA_DRIVER_SRC_EVENT_LOG_H

// A worker's log of its devices' identity and restart events (driver
// interface contract 11.3; decisions D-147, D-148): the records go into the
// worker's own LogQueue, rate-limited per kind and device by LogLimit. It
// replaces 5b-2b's event slot and the main thread's throttle.
//
// Worker thread only. Nothing after the constructor allocates, locks or
// makes a system call. A record the full queue refuses gives its count back
// to the limit, so that the next summary carries it (PR 182 M2); the queue
// counts the refused record itself in its drops.

#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/common/realtime.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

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

// The bound of a channel's `driver-device-exception` records, its first
// records and summaries together, per period (11.3; DI 0.28, D-306): what
// is over it is held in its slot's next summary, which counts it.
inline constexpr std::size_t EXCEPTION_RECORDS_PER_PERIOD = 1;

class EventLog {
public:
    // The log of `channel`'s devices into `queue`; a null queue logs
    // nothing. At most `exception_records` `driver-device-exception`
    // records go per period of `period_ns`. `channel` must outlive it. May
    // throw std::bad_alloc.
    EventLog(const CompiledChannel& channel, std::shared_ptr<LogQueue> queue,
             std::int64_t period_ns = LOG_LIMIT_PERIOD_NS,
             std::size_t exception_records = EXCEPTION_RECORDS_PER_PERIOD);

    // The events of `kind` of device `device` that the engine noted since
    // the last take: logged at once when the limit lets them, else held
    // and counted. `now_ns` is the monotonic clock, `wall_ns` the record's
    // time.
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
    // engine), limited per device and exception slot and by the channel's
    // bound: the record `driver-device-exception` at once, or held for the
    // slot's summary (11.3; DI 0.28, D-306).
    SCADA_RT void add_exceptions(std::size_t device,
                                 const ExceptionCount& counted,
                                 std::int64_t now_ns,
                                 std::int64_t wall_ns) noexcept;

    // Logs the summaries whose period ended by `now_ns`, as many as the
    // queue has room for; the rest stay due for the next call.
    SCADA_RT void due(std::int64_t now_ns, std::int64_t wall_ns) noexcept;

    // At the stop: logs held summaries while the queue has room, and true
    // when none is left. False when the queue is full with summaries still
    // held: the caller waits for room and calls it again. With `last`, logs
    // every one, room or not: a full queue drops them, and counts them in
    // its drops. The held `driver-device-exception` summaries go as one
    // record for the channel, their answers summed (11.3; D-306). Takes no
    // time of its own: the wait is the caller's, so this too is SCADA_RT.
    SCADA_RT bool flush(std::int64_t wall_ns, bool last) noexcept;

private:
    // The record of limit kind `kind` (a DeviceEvent, or DEVICE_EVENTS
    // plus a ChannelEvent) and key `key` (a device, or the channel's slot).
    // False if the queue refused the record.
    SCADA_RT bool push(std::size_t kind, std::size_t key,
                       const EventRecord& events, bool details,
                       std::int64_t wall_ns) noexcept;
    SCADA_RT bool push_device(std::size_t device, DeviceEvent kind,
                              const EventRecord& events, bool details,
                              std::int64_t wall_ns) noexcept;
    SCADA_RT bool push_channel(ChannelEvent kind, const EventRecord& events,
                               bool details, std::int64_t wall_ns) noexcept;
    // `driver-write-echo-mismatch` of the device named `name` (DI 0.20,
    // D-285): the last mismatch's sent and echoed fields when `details`.
    SCADA_RT bool push_echo_mismatch(std::string_view name,
                                     const EventRecord& events, bool details,
                                     std::int64_t wall_ns) noexcept;
    // `driver-stale-frame` of the device named `name` (DI 0.26): the last
    // dropped frame's expected and received unit ids when `details`.
    SCADA_RT bool push_stale_frame(std::string_view name,
                                   const EventRecord& events, bool details,
                                   std::int64_t wall_ns) noexcept;

    // Takes every held `driver-device-exception` summary into the stop's
    // one record, `fold_`; `first` is the one already taken.
    SCADA_RT void fold_exceptions(const LogSummary& first) noexcept;
    // That record: CHANNEL, DEVICES, CODES and COUNT (D-306). False if the
    // queue refused it.
    SCADA_RT bool push_fold(std::int64_t wall_ns) noexcept;

    // True if the channel's bound lets one more `driver-device-exception`
    // record go at `now_ns`; starts the next period of the bound when the
    // current one has ended.
    SCADA_RT bool exception_room(std::int64_t now_ns) noexcept;

    // `driver-device-exception` (DI 0.28) of `device`: `count` answers of
    // exception slot `slot`.
    SCADA_RT bool push_exceptions(std::size_t device, std::size_t slot,
                                  std::uint64_t count,
                                  std::int64_t wall_ns) noexcept;

    // `driver-serial-rs485` (DI 0.27): the RS-485 settings of `events`,
    // the port of the latest open, and their COUNT of opens.
    SCADA_RT bool push_serial_rs485(const EventRecord& events,
                                    std::int64_t wall_ns) noexcept;

    const CompiledChannel* channel_;
    std::shared_ptr<LogQueue> queue_;
    LogLimit limit_;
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
    std::vector<std::uint16_t> other_codes_;
    // The channel's bound on `driver-device-exception` records (D-306): the
    // records of its current period and the period's end.
    std::int64_t period_ns_;
    std::size_t exception_records_;
    std::size_t exceptions_logged_ = 0;
    std::int64_t exceptions_until_ns_ =
        std::numeric_limits<std::int64_t>::min();
    // The stop's one `driver-device-exception` record, while it waits for
    // room in the queue (D-306); `folded_` marks the devices it counts.
    struct Fold {
        bool pending = false;
        std::uint64_t count = 0;
        std::size_t devices = 0;
        std::size_t codes = 0;
    };
    Fold fold_;
    std::vector<std::uint8_t> folded_;  // fixed size, one per device
};

// A worker's stop (PR 182 M2): flushes `log` while its queue has room,
// calling `wait` between tries while it is full, at most `waits` times; then
// a last flush, which drops and counts what is still held, so that every
// held count reaches `log_dropped` as a drop if not as a record. `wall_ns`
// is the records' time. Not real-time: `wait` waits.
void flush_at_stop(EventLog& log, std::int64_t wall_ns, int waits,
                   const std::function<void()>& wait) noexcept;

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_EVENT_LOG_H
