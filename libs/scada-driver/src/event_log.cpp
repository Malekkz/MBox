#include "event_log.h"

#include "log_limit.h"
#include "scada/common/log.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity_run.h"
#include "scada/driver/transport.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::driver::detail {

namespace {

// The limit's first kind of exception slot: after the devices' and the
// channel's kinds (D-306).
constexpr std::size_t EXCEPTION_KINDS = DEVICE_EVENTS + CHANNEL_EVENTS;

// Decimal digits of the largest 64-bit unsigned value.
constexpr std::size_t DIGITS = 20;

// "address A value V quantity Q" of a write's echo record (D-285): one
// field each for what was sent and what was echoed, within the record's
// LOG_MAX_FIELDS.
class Fields {
public:
    Fields(std::uint32_t address, std::uint32_t value,
           std::uint32_t quantity) noexcept {
        append("address ");
        append(address);
        append(" value ");
        append(value);
        append(" quantity ");
        append(quantity);
    }
    [[nodiscard]] std::string_view view() const noexcept {
        return {buffer_.data(), length_};
    }

private:
    void append(std::string_view text) noexcept {
        const std::size_t room = buffer_.size() - length_;
        const std::size_t taken = std::min(text.size(), room);
        std::copy_n(text.data(), taken, buffer_.data() + length_);
        length_ += taken;
    }
    void append(std::uint32_t value) noexcept {
        const auto result = std::to_chars(
            buffer_.data() + length_, buffer_.data() + buffer_.size(), value);
        if (result.ec == std::errc{}) {
            length_ = static_cast<std::size_t>(result.ptr - buffer_.data());
        }
    }

    // Three labels (26 bytes) and three numbers of at most 10 digits.
    static constexpr std::size_t BYTES = 64;
    std::array<char, BYTES> buffer_{};
    std::size_t length_ = 0;
};

// `value` in decimal in `buffer`, without allocating.
class Number {
public:
    explicit Number(std::uint64_t value) noexcept {
        const auto result = std::to_chars(
            buffer_.data(), buffer_.data() + buffer_.size(), value);
        length_ = static_cast<std::size_t>(result.ptr - buffer_.data());
    }
    [[nodiscard]] std::string_view view() const noexcept {
        return {buffer_.data(), length_};
    }

private:
    std::array<char, DIGITS> buffer_{};
    std::size_t length_ = 0;
};

}  // namespace

std::string_view close_reason_text(CloseReason reason) noexcept {
    switch (reason) {
        case CloseReason::PEER:
            return "peer";
        case CloseReason::TIMEOUTS:
            return "time-outs";
        case CloseReason::NOT_RESUMED:
            return "not resumed";
        case CloseReason::PARTIAL:
            return "partial frame";
        case CloseReason::BROKEN:
            return "broken answer";
        case CloseReason::SIDE_EFFECT:
            return "side-effect read";
        case CloseReason::REFUSED:
            return "refused";
        case CloseReason::TIMED_OUT:
            return "timed out";
        case CloseReason::UNREACHABLE:
            return "unreachable";
        case CloseReason::OPEN_FAILED:
            return "open failed";
        case CloseReason::RECONFIGURED:
            return "reconfigured";
        case CloseReason::WRITE_TIMEOUT:
            return "write time-out";
        case CloseReason::NO_ACCESS:
            return "no access (install option SCADA_SERIAL_GROUP)";
    }
    return "unknown";
}

std::string_view reason_text(std::uint8_t reason) noexcept {
    switch (static_cast<MismatchReason>(reason)) {
        case MismatchReason::VALUE:
            return "value";
        case MismatchReason::ABSENT:
            return "absent";
        case MismatchReason::UNREADABLE:
            return "unreadable";
    }
    return "unknown";
}

EventLog::EventLog(const CompiledChannel& channel,
                   std::shared_ptr<LogQueue> queue, std::int64_t period_ns,
                   std::size_t exception_records)
    : channel_(&channel),
      queue_(std::move(queue)),
      // The channel's kinds after the devices', keyed on the limit's slot
      // of no key; then one kind per exception slot, keyed on the device
      // (D-306).
      limit_(EXCEPTION_KINDS + EXCEPTION_SLOTS, channel.devices.size(),
             period_ns),
      other_codes_(channel.devices.size(), 0),
      period_ns_(std::max<std::int64_t>(period_ns, 1)),
      exception_records_(exception_records),
      folded_(channel.devices.size(), 0) {}

bool EventLog::exception_room(std::int64_t now_ns) noexcept {
    if (now_ns >= exceptions_until_ns_) {
        constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();
        exceptions_until_ns_ =
            now_ns > NEVER - period_ns_ ? NEVER : now_ns + period_ns_;
        exceptions_logged_ = 0;
    }
    return exceptions_logged_ < exception_records_;
}

void EventLog::add_exceptions(std::size_t device, const ExceptionCount& counted,
                              std::int64_t now_ns,
                              std::int64_t wall_ns) noexcept {
    if (counted.count == 0 || device >= other_codes_.size()) {
        return;
    }
    const std::size_t slot = exception_slot(counted.code);
    if (slot == 0) {
        other_codes_[device] = counted.code;  // what its records name
    }
    const std::size_t which = EXCEPTION_KINDS + slot;
    if (!limit_.admit(which, device, now_ns, counted.count)) {
        return;
    }
    // The summaries already due are older: they take the bound's room
    // first, so that a key whose limit is idle at every period cannot keep
    // the others' summaries out. Over the bound, or refused by a full
    // queue: held for the slot's summary, which counts it (D-306).
    due(now_ns, wall_ns);
    if (exception_room(now_ns) &&
        push_exceptions(device, slot, counted.count, wall_ns)) {
        ++exceptions_logged_;
    } else {
        limit_.give_back(which, device, counted.count);
    }
}

void EventLog::add(std::size_t device, DeviceEvent kind,
                   const EventRecord& events, std::int64_t now_ns,
                   std::int64_t wall_ns) noexcept {
    if (events.count == 0) {
        return;
    }
    const auto which = static_cast<std::size_t>(kind);
    if (limit_.admit(which, device, now_ns, events.count) &&
        !push(which, device, events, events.has_details, wall_ns)) {
        limit_.give_back(which, device, events.count);
    }
}

void EventLog::add_channel(ChannelEvent kind, const EventRecord& events,
                           std::int64_t now_ns, std::int64_t wall_ns,
                           std::string_view port) noexcept {
    if (events.count == 0) {
        return;
    }
    if (kind == ChannelEvent::SERIAL_OPENED) {
        latest_open_ = events;  // what a summary of the period shows
        port_length_ = std::min(port.size(), port_.size());
        std::copy_n(port.begin(), port_length_, port_.begin());
    }
    const std::size_t which = DEVICE_EVENTS + static_cast<std::size_t>(kind);
    const std::size_t key = channel_->devices.size();
    if (limit_.admit(which, key, now_ns, events.count) &&
        !push(which, key, events, events.has_details, wall_ns)) {
        limit_.give_back(which, key, events.count);
    }
}

void EventLog::due(std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    LogSummary summary;
    // While the queue is full the summaries stay due, and go at a later
    // step once the Logger's thread made room, not a period later. One
    // refused all the same is given back, with a new period, so the loop
    // does not take it again.
    // Exception summaries only while the channel's bound has room: the
    // others stay due, in their order, for its next period (D-306).
    while ((!queue_ || !queue_->full()) &&
           limit_.next_due(now_ns, summary,
                           exception_room(now_ns)
                               ? std::numeric_limits<std::size_t>::max()
                               : EXCEPTION_KINDS)) {
        if (!push(summary.kind, summary.key,
                  EventRecord{.count = summary.count}, false, wall_ns)) {
            limit_.give_back(summary.kind, summary.key, summary.count);
        } else if (summary.kind >= EXCEPTION_KINDS) {
            ++exceptions_logged_;
        }
    }
}

bool EventLog::flush(std::int64_t wall_ns, bool last) noexcept {
    LogSummary summary;
    for (;;) {
        if (fold_.pending) {
            if (!last && queue_ && queue_->full()) {
                return false;
            }
            if (!push_fold(wall_ns) && !last) {
                return false;
            }
            fold_ = {};
            continue;
        }
        if (!last && queue_ && queue_->full()) {
            return !limit_.holds();
        }
        if (!limit_.next_held(summary)) {
            return true;
        }
        if (summary.kind >= EXCEPTION_KINDS) {
            fold_exceptions(summary);
            continue;
        }
        if (!push(summary.kind, summary.key,
                  EventRecord{.count = summary.count}, false, wall_ns) &&
            !last) {
            limit_.give_back(summary.kind, summary.key, summary.count);
            return false;
        }
    }
}

// The held exception summaries come last from `next_held`, the exception
// kinds being the last kinds, so the rest of them are all of them.
void EventLog::fold_exceptions(const LogSummary& first) noexcept {
    std::fill(folded_.begin(), folded_.end(), std::uint8_t{0});
    fold_ = {.pending = true};
    std::size_t last_slot = EXCEPTION_SLOTS;  // no slot yet
    const auto add = [&](const LogSummary& summary) noexcept {
        // A slot's summaries come together, one per device.
        const std::size_t slot = summary.kind - EXCEPTION_KINDS;
        if (slot != last_slot) {
            ++fold_.codes;
            last_slot = slot;
        }
        constexpr std::uint64_t MOST =
            std::numeric_limits<std::uint64_t>::max();
        fold_.count = fold_.count > MOST - summary.count
                          ? MOST
                          : fold_.count + summary.count;
        if (summary.key < folded_.size() && folded_[summary.key] == 0) {
            folded_[summary.key] = 1;
            ++fold_.devices;
        }
    };
    add(first);
    LogSummary summary;
    while (limit_.next_held(summary)) {
        add(summary);
    }
}

bool EventLog::push_fold(std::int64_t wall_ns) noexcept {
    if (!queue_) {
        return true;
    }
    const Number devices(fold_.devices);
    const Number codes(fold_.codes);
    const Number counted(fold_.count);
    return queue_->push(LogLevel::WARNING, wall_ns,
                        "exceptions answered, held at the stop",
                        {{"MESSAGE_ID", "driver-device-exception"},
                         {"CHANNEL", channel_->name},
                         {"DEVICES", devices.view()},
                         {"CODES", codes.view()},
                         {"COUNT", counted.view()}});
}

void flush_at_stop(EventLog& log, std::int64_t wall_ns, int waits,
                   const std::function<void()>& wait) noexcept {
    for (int step = 0; step < waits; ++step) {
        if (log.flush(wall_ns, false)) {
            return;
        }
        wait();
    }
    // Out of time: what is left is dropped, and counted (D-148).
    (void)log.flush(wall_ns, true);
}

// A summary carries the count of the events it stands for and no details:
// they were in the first record of the period, or in no record at all
// (D-148).
bool EventLog::push(std::size_t kind, std::size_t key,
                    const EventRecord& events, bool details,
                    std::int64_t wall_ns) noexcept {
    if (!queue_) {
        return true;  // nothing to log into: nothing to give back
    }
    if (kind >= EXCEPTION_KINDS) {
        return push_exceptions(key, kind - EXCEPTION_KINDS, events.count,
                               wall_ns);
    }
    if (kind >= DEVICE_EVENTS) {
        return push_channel(static_cast<ChannelEvent>(kind - DEVICE_EVENTS),
                            events, details, wall_ns);
    }
    if (key >= channel_->devices.size()) {
        return true;  // no device to name
    }
    return push_device(key, static_cast<DeviceEvent>(kind), events, details,
                       wall_ns);
}

bool EventLog::push_channel(ChannelEvent kind, const EventRecord& events,
                            bool details, std::int64_t wall_ns) noexcept {
    const std::string_view channel = channel_->name;
    const Number count(events.count);
    const std::string_view reason =
        close_reason_text(static_cast<CloseReason>(events.reason));
    switch (kind) {
        case ChannelEvent::LOST:
            if (!details) {
                return queue_->push(LogLevel::WARNING, wall_ns,
                                    "connection lost",
                                    {{"MESSAGE_ID", "driver-connection-lost"},
                                     {"CHANNEL", channel},
                                     {"COUNT", count.view()}});
            }
            return queue_->push(LogLevel::WARNING, wall_ns, "connection lost",
                                {{"MESSAGE_ID", "driver-connection-lost"},
                                 {"CHANNEL", channel},
                                 {"REASON", reason},
                                 {"COUNT", count.view()}});
        case ChannelEvent::REFUSED:
            if (!details) {
                return queue_->push(
                    LogLevel::WARNING, wall_ns, "connect failed",
                    {{"MESSAGE_ID", "driver-connection-refused"},
                     {"CHANNEL", channel},
                     {"COUNT", count.view()}});
            }
            return queue_->push(LogLevel::WARNING, wall_ns, "connect failed",
                                {{"MESSAGE_ID", "driver-connection-refused"},
                                 {"CHANNEL", channel},
                                 {"REASON", reason},
                                 {"COUNT", count.view()}});
        case ChannelEvent::SERIAL_OPENED: {
            // A summary carries the latest open's fields, with the count of
            // the opens it stands for (0.27).
            EventRecord shown = latest_open_;
            shown.count = events.count;
            return push_serial_rs485(details ? events : shown, wall_ns);
        }
        case ChannelEvent::CLOSED:
            if (!details) {
                return queue_->push(LogLevel::WARNING, wall_ns,
                                    "connection closed by the driver",
                                    {{"MESSAGE_ID", "driver-connection-closed"},
                                     {"CHANNEL", channel},
                                     {"COUNT", count.view()}});
            }
            return queue_->push(LogLevel::WARNING, wall_ns,
                                "connection closed by the driver",
                                {{"MESSAGE_ID", "driver-connection-closed"},
                                 {"CHANNEL", channel},
                                 {"REASON", reason},
                                 {"COUNT", count.view()}});
    }
    return true;  // no such kind: nothing to log
}

bool EventLog::push_echo_mismatch(std::string_view name,
                                  const EventRecord& events, bool details,
                                  std::int64_t wall_ns) noexcept {
    constexpr std::string_view MESSAGE = "write echo mismatch";
    const std::string_view channel = channel_->name;
    const Number count(events.count);
    if (!details) {
        return queue_->push(LogLevel::WARNING, wall_ns, MESSAGE,
                            {{"MESSAGE_ID", "driver-write-echo-mismatch"},
                             {"CHANNEL", channel},
                             {"DEVICE", name},
                             {"COUNT", count.view()}});
    }
    const Fields sent(events.echo.sent_address, events.echo.sent_value,
                      events.echo.sent_quantity);
    const Fields echoed(events.echo.echo_address, events.echo.echo_value,
                        events.echo.echo_quantity);
    return queue_->push(LogLevel::WARNING, wall_ns, MESSAGE,
                        {{"MESSAGE_ID", "driver-write-echo-mismatch"},
                         {"CHANNEL", channel},
                         {"DEVICE", name},
                         {"SENT", sent.view()},
                         {"ECHO", echoed.view()},
                         {"COUNT", count.view()}});
}

// A dropped frame's record (DI 11.3, 0.26): RECEIVED_UNIT only when the
// frame told its unit (a TCP answer of an older transaction does not).
bool EventLog::push_stale_frame(std::string_view name,
                                const EventRecord& events, bool details,
                                std::int64_t wall_ns) noexcept {
    constexpr std::string_view MESSAGE = "stale frame dropped";
    constexpr std::string_view STALE_ID = "driver-stale-frame";
    const std::string_view channel = channel_->name;
    const Number count(events.count);
    if (!details) {
        return queue_->push(LogLevel::WARNING, wall_ns, MESSAGE,
                            {{"MESSAGE_ID", STALE_ID},
                             {"CHANNEL", channel},
                             {"DEVICE", name},
                             {"COUNT", count.view()}});
    }
    const Number expected(events.expected_unit);
    if (!events.received_unit) {
        return queue_->push(LogLevel::WARNING, wall_ns, MESSAGE,
                            {{"MESSAGE_ID", STALE_ID},
                             {"CHANNEL", channel},
                             {"DEVICE", name},
                             {"EXPECTED_UNIT", expected.view()},
                             {"COUNT", count.view()}});
    }
    const Number received(*events.received_unit);
    return queue_->push(LogLevel::WARNING, wall_ns, MESSAGE,
                        {{"MESSAGE_ID", STALE_ID},
                         {"CHANNEL", channel},
                         {"DEVICE", name},
                         {"EXPECTED_UNIT", expected.view()},
                         {"RECEIVED_UNIT", received.view()},
                         {"COUNT", count.view()}});
}

namespace {

// The RS485 field of `driver-serial-rs485` (DI 0.27).
std::string_view rs485_state_text(Rs485::State state) noexcept {
    switch (state) {
        case Rs485::State::ON:
            return "on";
        case Rs485::State::OFF:
            return "off";
        case Rs485::State::NOT_SUPPORTED:
            return "not supported";
        case Rs485::State::NOT_READ:
            return "not read";
        case Rs485::State::UNREADABLE:
            break;
    }
    return "unknown";
}

// Text built in a fixed buffer, cut at its size: the record's DELAYS,
// ERRNO and message are built without allocating.
template <std::size_t SIZE>
class FixedText {
public:
    FixedText& append(std::string_view text) noexcept {
        const std::size_t taken = std::min(SIZE - length_, text.size());
        std::copy_n(text.begin(), taken, buffer_.begin() + length_);
        length_ += taken;
        return *this;
    }
    FixedText& append_number(std::uint64_t value) noexcept {
        char* const begin = buffer_.data() + length_;
        const auto result =
            std::to_chars(begin, buffer_.data() + buffer_.size(), value);
        if (result.ec == std::errc{}) {
            length_ += static_cast<std::size_t>(result.ptr - begin);
        }
        return *this;
    }
    [[nodiscard]] std::string_view view() const noexcept {
        return {buffer_.data(), length_};
    }

private:
    std::array<char, SIZE> buffer_{};
    std::size_t length_ = 0;
};

// The DELAYS field: "before <n> ms, after <m> ms", the two delays folded
// into one field, as a record holds at most LOG_MAX_FIELDS (the lead's
// correction on #106, D-15). "before 4294967295 ms, after 4294967295 ms"
// is 41 characters.
constexpr std::size_t DELAYS_BYTES = 48;

// The errno of a TIOCGRS485 request that failed, named with its text: a
// fixed table of the likely ones, not strerror, whose text is the C
// library's and whose buffer is not ours.
struct ErrnoName {
    int error;
    std::string_view text;
};
constexpr std::array<ErrnoName, 8> ERRNO_NAMES{{
    {ENOTTY, "ENOTTY: inappropriate ioctl for device"},
    {EINVAL, "EINVAL: invalid argument"},
    {EIO, "EIO: input/output error"},
    {ENODEV, "ENODEV: no such device"},
    {ENXIO, "ENXIO: no such device or address"},
    {EPERM, "EPERM: operation not permitted"},
    {EACCES, "EACCES: permission denied"},
    {EBADF, "EBADF: bad file descriptor"},
}};

// "errno <n>": an errno the table does not name, up to 26 bytes.
constexpr std::size_t ERRNO_BYTES = 32;

// The message of `driver-serial-rs485`. A port's path longer than a field
// (LOG_MAX_VALUE_BYTES) is cut in PORT, so the message names it whole
// (D-207 S1): at most 20 + SERIAL_PATH_MAX_BYTES bytes, within
// LOG_MAX_MESSAGE_BYTES.
constexpr std::string_view OPENED_MESSAGE = "serial port opened";
constexpr std::size_t MESSAGE_BYTES =
    OPENED_MESSAGE.size() + 2 + SERIAL_PATH_MAX_BYTES;
static_assert(MESSAGE_BYTES <= LOG_MAX_MESSAGE_BYTES);

}  // namespace

std::string_view rs485_errno_name(int error) noexcept {
    for (const ErrnoName& name : ERRNO_NAMES) {
        if (name.error == error) {
            return name.text;
        }
    }
    return {};
}

namespace {

// The CODE of `driver-device-exception`: two upper-case hex digits, as
// annex A writes a code, or four for a code above FF (D-306).
class CodeText {
public:
    explicit CodeText(std::uint16_t code) noexcept {
        constexpr std::string_view HEX = "0123456789ABCDEF";
        constexpr std::uint16_t ONE_BYTE = 0xFF;
        constexpr std::size_t BITS = 4;
        constexpr unsigned NIBBLE = 0xF;
        length_ = code > ONE_BYTE ? buffer_.size() : 2;
        for (std::size_t at = 0; at < length_; ++at) {
            const std::size_t shift = BITS * (length_ - 1 - at);
            buffer_.at(at) =
                HEX.at((static_cast<unsigned>(code) >> shift) & NIBBLE);
        }
    }
    [[nodiscard]] std::string_view view() const noexcept {
        return {buffer_.data(), length_};
    }

private:
    std::array<char, 4> buffer_{};
    std::size_t length_ = 0;
};

}  // namespace

bool EventLog::push_exceptions(std::size_t device, std::size_t slot,
                               std::uint64_t count,
                               std::int64_t wall_ns) noexcept {
    if (!queue_ || device >= channel_->devices.size() ||
        slot >= EXCEPTION_SLOTS) {
        return true;  // nothing to log into or to name
    }
    const auto code =
        slot == 0 ? other_codes_[device] : static_cast<std::uint16_t>(slot);
    const CodeText text(code);
    const Number counted(count);
    return queue_->push(LogLevel::WARNING, wall_ns, "exception answered",
                        {{"MESSAGE_ID", "driver-device-exception"},
                         {"CHANNEL", channel_->name},
                         {"DEVICE", channel_->devices[device].name},
                         {"CODE", text.view()},
                         {"COUNT", counted.view()}});
}

bool EventLog::push_serial_rs485(const EventRecord& events,
                                 std::int64_t wall_ns) noexcept {
    static constexpr std::string_view RS485_ID = "driver-serial-rs485";
    const std::string_view channel = channel_->name;
    const std::string_view port(port_.data(), port_length_);
    FixedText<MESSAGE_BYTES> message;
    message.append(OPENED_MESSAGE);
    if (port.size() > LOG_MAX_VALUE_BYTES) {
        message.append(": ").append(port);
    }
    const Number count(events.count);
    const Rs485& rs485 = events.rs485;
    const std::string_view state = rs485_state_text(rs485.state);
    if (rs485.state == Rs485::State::ON) {
        // Eight fields, LOG_MAX_FIELDS: the two delays are one.
        FixedText<DELAYS_BYTES> delays;
        delays.append("before ")
            .append_number(rs485.delay_before_ms)
            .append(" ms, after ")
            .append_number(rs485.delay_after_ms)
            .append(" ms");
        return queue_->push(
            LogLevel::NOTICE, wall_ns, message.view(),
            {{"MESSAGE_ID", RS485_ID},
             {"CHANNEL", channel},
             {"PORT", port},
             {"RS485", state},
             {"RTS_ON_SEND", rs485.rts_on_send ? "1" : "0"},
             {"RTS_AFTER_SEND", rs485.rts_after_send ? "1" : "0"},
             {"DELAYS", delays.view()},
             {"COUNT", count.view()}});
    }
    if (rs485.state == Rs485::State::OFF ||
        rs485.state == Rs485::State::NOT_READ) {
        return queue_->push(LogLevel::NOTICE, wall_ns, message.view(),
                            {{"MESSAGE_ID", RS485_ID},
                             {"CHANNEL", channel},
                             {"PORT", port},
                             {"RS485", state},
                             {"COUNT", count.view()}});
    }
    // Not supported (ENOTTY, EINVAL), or a request that failed otherwise:
    // its errno, named with its text, else "errno <n>".
    // An errno is positive (POSIX).
    FixedText<ERRNO_BYTES> number;
    number.append("errno ").append_number(
        static_cast<std::uint64_t>(rs485.error));
    const std::string_view named = rs485_errno_name(rs485.error);
    return queue_->push(LogLevel::NOTICE, wall_ns, message.view(),
                        {{"MESSAGE_ID", RS485_ID},
                         {"CHANNEL", channel},
                         {"PORT", port},
                         {"RS485", state},
                         {"ERRNO", named.empty() ? number.view() : named},
                         {"COUNT", count.view()}});
}

bool EventLog::push_device(std::size_t device, DeviceEvent kind,
                           const EventRecord& events, bool details,
                           std::int64_t wall_ns) noexcept {
    const std::string_view channel = channel_->name;
    const std::string_view name = channel_->devices[device].name;
    const Number count(events.count);
    const std::string_view text(events.text.data(),
                                std::min(events.length, events.text.size()));
    switch (kind) {
        case DeviceEvent::MISMATCH: {
            if (!details) {
                return queue_->push(LogLevel::WARNING, wall_ns,
                                    "identity mismatch",
                                    {{"MESSAGE_ID", "driver-identity-mismatch"},
                                     {"CHANNEL", channel},
                                     {"DEVICE", name},
                                     {"COUNT", count.view()}});
            }
            const Number check(events.check);
            return queue_->push(LogLevel::WARNING, wall_ns, "identity mismatch",
                                {{"MESSAGE_ID", "driver-identity-mismatch"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"REASON", reason_text(events.reason)},
                                 {"CHECK", check.view()},
                                 {"VALUE", text},
                                 {"COUNT", count.view()}});
        }
        case DeviceEvent::MATCH:
            if (!details) {
                return queue_->push(LogLevel::NOTICE, wall_ns,
                                    "identity matched",
                                    {{"MESSAGE_ID", "driver-identity-matched"},
                                     {"CHANNEL", channel},
                                     {"DEVICE", name},
                                     {"COUNT", count.view()}});
            }
            return queue_->push(LogLevel::NOTICE, wall_ns, "identity matched",
                                {{"MESSAGE_ID", "driver-identity-matched"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"IDENTITY", text},
                                 {"COUNT", count.view()}});
        case DeviceEvent::DEMOTED:
            return queue_->push(LogLevel::WARNING, wall_ns, "device demoted",
                                {{"MESSAGE_ID", "driver-device-demoted"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"COUNT", count.view()}});
        case DeviceEvent::RECOVERED:
            return queue_->push(LogLevel::NOTICE, wall_ns, "device recovered",
                                {{"MESSAGE_ID", "driver-device-recovered"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"COUNT", count.view()}});
        case DeviceEvent::POINT_ABSENT: {
            if (!details) {
                return queue_->push(LogLevel::WARNING, wall_ns, "points absent",
                                    {{"MESSAGE_ID", "driver-point-absent"},
                                     {"CHANNEL", channel},
                                     {"DEVICE", name},
                                     {"COUNT", count.view()}});
            }
            const Number points(events.check);
            return queue_->push(LogLevel::WARNING, wall_ns, "points absent",
                                {{"MESSAGE_ID", "driver-point-absent"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"POINTS", points.view()},
                                 {"COUNT", count.view()}});
        }
        case DeviceEvent::REFUSING:
            return queue_->push(LogLevel::WARNING, wall_ns,
                                "device refusing service",
                                {{"MESSAGE_ID", "driver-device-refusing"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"COUNT", count.view()}});
        case DeviceEvent::SERVING:
            return queue_->push(LogLevel::NOTICE, wall_ns,
                                "device serving again",
                                {{"MESSAGE_ID", "driver-device-serving"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"COUNT", count.view()}});
        case DeviceEvent::ECHO_MISMATCH:
            return push_echo_mismatch(name, events, details, wall_ns);
        case DeviceEvent::STALE_FRAME:
            return push_stale_frame(name, events, details, wall_ns);
        case DeviceEvent::TEXT_OVER_BOUND: {
            // Once per device: the bound in BOUND (DI 5.1, D-238).
            const Number bound(events.check);
            return queue_->push(LogLevel::WARNING, wall_ns,
                                "decoded text over the device's bound",
                                {{"MESSAGE_ID", "driver-text-over-bound"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"BOUND", bound.view()}});
        }
        case DeviceEvent::RESTART:
            return queue_->push(LogLevel::WARNING, wall_ns, "device restart",
                                {{"MESSAGE_ID", "driver-device-restart"},
                                 {"CHANNEL", channel},
                                 {"DEVICE", name},
                                 {"COUNT", count.view()}});
    }
    return true;  // no such kind: nothing to log
}

}  // namespace scada::driver::detail
