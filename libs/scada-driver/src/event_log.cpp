#include "event_log.h"

#include "event_limit.h"
#include "scada/common/log.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/exchange.h"
#include "scada/driver/identity_run.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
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
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::driver::detail {

namespace {

// The limit's first kind of exception slot: after the devices' and the
// channel's kinds (D-306).
constexpr std::size_t EXCEPTION_KINDS = DEVICE_EVENTS + CHANNEL_EVENTS;
// The channel's kinds by their place after the devices' kinds.
constexpr std::array<ChannelEvent, CHANNEL_EVENTS> CHANNEL_KINDS{
    ChannelEvent::LOST, ChannelEvent::REFUSED, ChannelEvent::CLOSED,
    ChannelEvent::SERIAL_OPENED};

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

// The fields of one record, up to LOG_MAX_FIELDS; one more is dropped.
class Record {
public:
    Record& add(std::string_view key, std::string_view value) noexcept {
        if (size_ < fields_.size()) {
            fields_.at(size_) = {.key = key, .value = value};
            ++size_;
        }
        return *this;
    }
    [[nodiscard]] bool full() const noexcept { return size_ == fields_.size(); }
    [[nodiscard]] std::span<const LogField> fields() const noexcept {
        return {fields_.data(), size_};
    }

private:
    std::array<LogField, LOG_MAX_FIELDS> fields_{};
    std::size_t size_ = 0;
};

// A wall time in µs since the epoch, the unit of journald's
// __REALTIME_TIMESTAMP (D-314; D-47's LAST_LATE_MONO_US).
std::uint64_t micros(std::int64_t wall_ns) noexcept {
    constexpr std::int64_t NS_PER_US = 1000;
    return static_cast<std::uint64_t>(std::max<std::int64_t>(wall_ns, 0) /
                                      NS_PER_US);
}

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

namespace {

// The devices' kinds of record that keep details while their first record
// waits (D-314), and their place among a device's kept details.
// A lost side-effect read keeps its range in `lost_` instead (D-322).
constexpr std::size_t DETAIL_KINDS = 7;
constexpr std::size_t NO_DETAIL = DETAIL_KINDS;

// The kinds in the order of their places; the first TEXT_KINDS keep a
// text too.
constexpr std::array<DeviceEvent, DETAIL_KINDS> DETAIL_ORDER{
    DeviceEvent::MISMATCH,      DeviceEvent::MATCH,
    DeviceEvent::POINT_ABSENT,  DeviceEvent::TEXT_OVER_BOUND,
    DeviceEvent::ECHO_MISMATCH, DeviceEvent::STALE_FRAME,
    DeviceEvent::SAMPLE_KIND};

// The name of a raw kind as the configuration's raw types say it (CS A.1):
// the KIND and RAW_TYPE of `driver-sample-kind` (D-376).
std::string_view raw_kind_text(std::uint8_t kind) noexcept {
    switch (static_cast<RawKind>(kind)) {
        case RawKind::BOOL:
            return "bool";
        case RawKind::SIGNED:
            return "signed";
        case RawKind::UNSIGNED:
            return "unsigned";
        case RawKind::FLOAT:
            return "float";
        case RawKind::STRING:
            return "string";
        case RawKind::TIME:
            return "time";
    }
    return "unknown";
}

std::size_t detail_place(DeviceEvent kind) noexcept {
    const auto* found =
        std::find(DETAIL_ORDER.begin(), DETAIL_ORDER.end(), kind);
    return static_cast<std::size_t>(found - DETAIL_ORDER.begin());
}

// The devices' kinds that keep a text: an identity mismatch's VALUE and a
// match's IDENTITY.
constexpr std::size_t TEXT_KINDS = 2;

// The stop record's place for the exception slots, one kind together.
constexpr std::size_t EXCEPTION_FOLD = EXCEPTION_KINDS;

}  // namespace

std::string_view held_kind_name(std::size_t kind) noexcept {
    if (kind < DEVICE_EVENTS) {
        switch (static_cast<DeviceEvent>(kind)) {
            case DeviceEvent::MISMATCH:
                return "identity mismatch";
            case DeviceEvent::MATCH:
                return "identity matched";
            case DeviceEvent::RESTART:
                return "device restart";
            case DeviceEvent::DEMOTED:
                return "device demoted";
            case DeviceEvent::RECOVERED:
                return "device recovered";
            case DeviceEvent::POINT_ABSENT:
                return "points absent";
            case DeviceEvent::TEXT_OVER_BOUND:
                return "decoded text over the device's bound";
            case DeviceEvent::REFUSING:
                return "device refusing service";
            case DeviceEvent::SERVING:
                return "device serving again";
            case DeviceEvent::ECHO_MISMATCH:
                return "write echo mismatch";
            case DeviceEvent::STALE_FRAME:
                return "stale frame dropped";
            case DeviceEvent::SIDE_EFFECT_LOST:
                return "side-effect lost";
            case DeviceEvent::SAMPLE_KIND:
                return "wrong sample kind";
        }
        return "unknown";
    }
    if (kind < EXCEPTION_KINDS) {
        switch (static_cast<ChannelEvent>(kind - DEVICE_EVENTS)) {
            case ChannelEvent::LOST:
                return "connection lost";
            case ChannelEvent::REFUSED:
                return "connect failed";
            case ChannelEvent::CLOSED:
                return "connection closed by the driver";
            case ChannelEvent::SERIAL_OPENED:
                return "serial port opened";
        }
        return "unknown";
    }
    return "exception answered";
}

std::size_t held_kinds_text(std::string_view reason,
                            std::span<const std::string_view> names,
                            std::span<char> out) noexcept {
    constexpr std::string_view PREFIX = "records held at the ";
    constexpr std::string_view SEPARATOR = ", ";
    constexpr std::string_view HEAD = ", and ";
    constexpr std::string_view TAIL = " more";
    // ", and 18446744073709551615 more" at most.
    constexpr std::size_t MORE_BYTES = 32;
    // The room kept for ", and <n> more": n is at most the number of names,
    // so the room is that number's digits, not the widest count's (D-322:
    // seventeen kinds' names fit 384 bytes whole).
    constexpr std::size_t DECIMAL = 10;
    std::size_t digits = 1;
    for (std::size_t rest = names.size(); rest >= DECIMAL; rest /= DECIMAL) {
        ++digits;
    }
    const std::size_t more_room = HEAD.size() + digits + TAIL.size();
    std::size_t length = 0;
    const auto put = [&](std::string_view text) noexcept {
        const std::size_t taken = std::min(text.size(), out.size() - length);
        std::copy_n(text.begin(), taken,
                    out.begin() + static_cast<std::ptrdiff_t>(length));
        length += taken;
    };
    put(PREFIX);
    put(reason);
    put(": ");
    for (std::size_t at = 0; at < names.size(); ++at) {
        const std::size_t extra =
            (at == 0 ? 0 : SEPARATOR.size()) + names[at].size();
        const bool last = at + 1 == names.size();
        if (length + extra + (last ? 0 : more_room) > out.size()) {
            // The names that do not fit are counted, never their counts.
            std::array<char, MORE_BYTES> more{};
            std::copy(HEAD.begin(), HEAD.end(), more.begin());
            const auto result =
                std::to_chars(more.data() + HEAD.size(),
                              more.data() + more.size(), names.size() - at);
            auto used = static_cast<std::size_t>(result.ptr - more.data());
            const std::size_t room = more.size() - used;
            std::copy_n(TAIL.begin(), std::min(TAIL.size(), room),
                        more.begin() + static_cast<std::ptrdiff_t>(used));
            used += std::min(TAIL.size(), room);
            put({more.data(), used});
            return length;
        }
        if (at != 0) {
            put(SEPARATOR);
        }
        put(names[at]);
    }
    return length;
}

SpaceNames::SpaceNames(const FrameProtocol& protocol) noexcept {
    for (std::size_t space = 0; space < COUNT; ++space) {
        names_.at(space) =
            protocol.space_name(static_cast<std::uint32_t>(space));
    }
}

SCADA_RT std::string_view SpaceNames::of(std::uint32_t space) const noexcept {
    return space < COUNT ? names_.at(space) : std::string_view{};
}

EventLog::EventLog(const CompiledChannel& channel,
                   std::shared_ptr<LogQueue> queue, std::int64_t period_ns,
                   std::size_t budget, const SpaceNames* names)
    : channel_(&channel),
      queue_(std::move(queue)),
      // The devices' kinds, keyed on the device; the channel's, keyless;
      // then one kind per exception slot, keyed on the device (D-306).
      limit_(EXCEPTION_KINDS + EXCEPTION_SLOTS, channel.devices.size(),
             period_ns, DEVICE_EVENTS, CHANNEL_EVENTS),
      other_codes_(channel.devices.size(), 0),
      details_(channel.devices.size() * DETAIL_KINDS + CHANNEL_EVENTS),
      texts_(channel.devices.size() * TEXT_KINDS),
      period_ns_(std::max<std::int64_t>(period_ns, 1)),
      budget_(std::max<std::size_t>(budget, 1)),
      folded_(channel.devices.size(), 0),
      lost_(channel.devices.size()),
      names_(names) {}

void EventLog::set_budget(std::size_t budget) noexcept {
    budget_ = std::max<std::size_t>(budget, 1);
}

void EventLog::carry_window(const EventLog& from) noexcept {
    window_until_ns_ = from.window_until_ns_;
    logged_ = from.logged_;
    used_ = from.used_;
    turn_ = from.turn_;
}

void EventLog::renew(std::int64_t now_ns) noexcept {
    if (now_ns < window_until_ns_) {
        return;
    }
    constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();
    window_until_ns_ =
        now_ns > NEVER - period_ns_ ? NEVER : now_ns + period_ns_;
    logged_ = 0;
    used_ = {0, 0};
    turn_ = turn_ == FIRSTS ? SUMMARIES : FIRSTS;
}

bool EventLog::may_send(Class which, bool other_waits) const noexcept {
    // The budget's room is `drain`'s to check, before it asks.
    // Half each, the first records the odd one; at a budget of 1, the
    // window's turn. A class's share the other leaves unused is free.
    std::size_t share = which == FIRSTS ? (budget_ + 1) / 2 : budget_ / 2;
    if (budget_ == 1) {
        share = turn_ == which ? 1 : 0;
    }
    return used_.at(which) < share || !other_waits;
}

void EventLog::drain(std::int64_t now_ns, std::int64_t wall_ns,
                     std::optional<std::size_t> fresh_kind,
                     std::size_t fresh_key) noexcept {
    renew(now_ns);
    // A reload's record, outside the budget, when the queue has room.
    if (reload_fold_.pending) {
        (void)send_reload_fold(wall_ns, false);
    }
    // Without room nothing is scanned: one comparison per call (D-314).
    while (logged_ < budget_ && (!queue_ || !queue_->full())) {
        const bool firsts = limit_.first_waits();
        const bool summaries = limit_.summary_may_be_due(now_ns);
        if (!firsts && !summaries) {
            return;
        }
        HeldEvents events;
        Class which = SUMMARIES;
        if (firsts && may_send(FIRSTS, summaries)) {
            (void)limit_.take_first(events);
            which = FIRSTS;
        } else if (!summaries || !may_send(SUMMARIES, firsts)) {
            return;
        } else if (!limit_.take_summary(now_ns, events)) {
            continue;  // none was due after all: the limit knows now
        }
        // A first record admitted in this call goes as it came, not held.
        const bool fresh = which == FIRSTS && fresh_kind.has_value() &&
                           *fresh_kind == events.kind &&
                           fresh_key == events.key;
        if (!send(events, !fresh, wall_ns)) {
            limit_.put_back(events);
            return;
        }
        ++logged_;
        ++used_.at(which);
    }
}

bool EventLog::send(const HeldEvents& events, bool held,
                    std::int64_t wall_ns) noexcept {
    const RecordTiming timing{.held = held,
                              .count = events.count,
                              .first_ns = events.first_wall_ns,
                              .last_ns = events.last_wall_ns};
    if (!events.first) {
        // A summary carries the count of the events it stands for and no
        // details (D-148).
        return push(events.kind, events.key, EventRecord{.count = events.count},
                    false, timing, wall_ns);
    }
    EventRecord record;
    load_details(events.key, events.kind, record);
    record.count = events.count;
    return push(events.kind, events.key, record, record.has_details, timing,
                wall_ns);
}

void EventLog::keep_details(std::size_t key, std::size_t kind,
                            const EventRecord& events) noexcept {
    const Detail detail{.echo = events.echo,
                        .received_unit = events.received_unit,
                        .check = events.check,
                        .expected_unit = events.expected_unit,
                        .reason = events.reason,
                        .has_details = events.has_details};
    if (kind < DEVICE_EVENTS) {
        if (static_cast<DeviceEvent>(kind) == DeviceEvent::SIDE_EFFECT_LOST) {
            if (key < lost_.size()) {
                lost_[key] = {.first = events.lost.first,
                              .last = events.lost.last,
                              .space = events.lost.space,
                              .has_details = events.has_details};
            }
            return;
        }
        const std::size_t place = detail_place(static_cast<DeviceEvent>(kind));
        if (key >= other_codes_.size() || place == NO_DETAIL) {
            return;
        }
        details_[key * DETAIL_KINDS + place] = detail;
        if (place < TEXT_KINDS) {
            Text& text = texts_[key * TEXT_KINDS + place];
            text.length = std::min(events.length, text.text.size());
            std::copy_n(events.text.begin(), text.length, text.text.begin());
        }
        return;
    }
    if (kind < EXCEPTION_KINDS) {
        details_[other_codes_.size() * DETAIL_KINDS + kind - DEVICE_EVENTS] =
            detail;
    }
}

void EventLog::load_details(std::size_t key, std::size_t kind,
                            EventRecord& out) const noexcept {
    if (kind ==
        DEVICE_EVENTS + static_cast<std::size_t>(ChannelEvent::SERIAL_OPENED)) {
        out = latest_open_;  // the latest open's settings (0.27)
        return;
    }
    const Detail* detail = nullptr;
    const Text* text = nullptr;
    if (kind < DEVICE_EVENTS) {
        if (static_cast<DeviceEvent>(kind) == DeviceEvent::SIDE_EFFECT_LOST) {
            if (key < lost_.size()) {
                const KeptLoss& kept = lost_[key];
                out.lost = {.space = kept.space,
                            .first = kept.first,
                            .last = kept.last};
                out.has_details = kept.has_details;
            }
            return;
        }
        const std::size_t place = detail_place(static_cast<DeviceEvent>(kind));
        if (key >= other_codes_.size() || place == NO_DETAIL) {
            return;
        }
        detail = &details_[key * DETAIL_KINDS + place];
        if (place < TEXT_KINDS) {
            text = &texts_[key * TEXT_KINDS + place];
        }
    } else if (kind < EXCEPTION_KINDS) {
        detail = &details_[other_codes_.size() * DETAIL_KINDS + kind -
                           DEVICE_EVENTS];
    } else {
        return;
    }
    out.echo = detail->echo;
    out.received_unit = detail->received_unit;
    out.check = detail->check;
    out.expected_unit = detail->expected_unit;
    out.reason = detail->reason;
    out.has_details = detail->has_details;
    if (text != nullptr) {
        out.length = text->length;
        std::copy_n(text->text.begin(), text->length, out.text.begin());
    }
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
    if (limit_.admit(which, device, now_ns, wall_ns, counted.count) ==
        EventLimit::Admit::FIRST) {
        drain(now_ns, wall_ns, which, device);
    }
}

void EventLog::add(std::size_t device, DeviceEvent kind,
                   const EventRecord& events, std::int64_t now_ns,
                   std::int64_t wall_ns) noexcept {
    if (events.count == 0) {
        return;
    }
    const auto which = static_cast<std::size_t>(kind);
    const std::int64_t event_ns =
        events.time_ns != 0 ? events.time_ns : wall_ns;
    const EventLimit::Admit admitted =
        limit_.admit(which, device, now_ns, event_ns, events.count);
    // A waiting first record gives its latest details when it goes.
    if (admitted == EventLimit::Admit::FIRST ||
        (admitted == EventLimit::Admit::JOINED && events.has_details)) {
        keep_details(device, which, events);
    }
    if (admitted == EventLimit::Admit::FIRST) {
        drain(now_ns, wall_ns, which, device);
    }
}

void EventLog::add_channel(ChannelEvent kind, const EventRecord& events,
                           std::int64_t now_ns, std::int64_t wall_ns,
                           std::string_view port) noexcept {
    if (events.count == 0) {
        return;
    }
    if (kind == ChannelEvent::SERIAL_OPENED) {
        latest_open_ = events;  // what a later record of the period shows
        port_length_ = std::min(port.size(), port_.size());
        std::copy_n(port.begin(), port_length_, port_.begin());
    }
    const std::size_t which = DEVICE_EVENTS + static_cast<std::size_t>(kind);
    const std::size_t key = channel_->devices.size();
    const std::int64_t event_ns =
        events.time_ns != 0 ? events.time_ns : wall_ns;
    const EventLimit::Admit admitted =
        limit_.admit(which, key, now_ns, event_ns, events.count);
    if (admitted == EventLimit::Admit::FIRST ||
        (admitted == EventLimit::Admit::JOINED && events.has_details)) {
        keep_details(key, which, events);
    }
    if (admitted == EventLimit::Admit::FIRST) {
        drain(now_ns, wall_ns, which, key);
    }
}

void EventLog::due(std::int64_t now_ns, std::int64_t wall_ns) noexcept {
    drain(now_ns, wall_ns);
}

bool EventLog::flush(std::int64_t wall_ns, bool last) noexcept {
    if (!send_reload_fold(wall_ns, last)) {
        return false;
    }
    for (;;) {
        if (fold_.pending) {
            if (!last && queue_ && queue_->full()) {
                return false;
            }
            if (!push_fold(fold_, folded_kinds_, "stop", wall_ns) && !last) {
                return false;
            }
            fold_ = {};
            continue;
        }
        HeldEvents held;
        if (!limit_.next_held(held)) {
            return true;
        }
        fold(held);
    }
}

void EventLog::fold(const HeldEvents& first) noexcept {
    std::fill(folded_.begin(), folded_.end(), std::uint8_t{0});
    folded_kinds_.fill(0);
    fold_ = {.pending = true};
    const auto take = [this](const HeldEvents& held) noexcept {
        constexpr std::uint64_t MOST =
            std::numeric_limits<std::uint64_t>::max();
        fold_.count =
            fold_.count > MOST - held.count ? MOST : fold_.count + held.count;
        ++fold_.records;
        const std::size_t kind = std::min(held.kind, EXCEPTION_FOLD);
        if (kind == EXCEPTION_FOLD) {
            fold_.exceptions = fold_.exceptions > MOST - held.count
                                   ? MOST
                                   : fold_.exceptions + held.count;
        }
        if (folded_kinds_.at(kind) == 0) {
            folded_kinds_.at(kind) = 1;
            ++fold_.kinds;
        }
        if (held.key < folded_.size() && folded_[held.key] == 0) {
            folded_[held.key] = 1;
            ++fold_.devices;
        }
    };
    take(first);
    HeldEvents held;
    while (limit_.next_held(held)) {
        take(held);
    }
}

bool EventLog::push_fold(const Fold& counts, const FoldKinds& kinds_in,
                         std::string_view reason,
                         std::int64_t wall_ns) noexcept {
    if (!queue_) {
        return true;
    }
    std::array<std::string_view, EXCEPTION_FOLD + 1> names{};
    std::size_t named = 0;
    for (std::size_t kind = 0; kind <= EXCEPTION_FOLD; ++kind) {
        if (kinds_in.at(kind) != 0) {
            names.at(named) = held_kind_name(kind);
            ++named;
        }
    }
    std::array<char, LOG_MAX_MESSAGE_BYTES> message{};
    const std::size_t length = held_kinds_text(
        reason, std::span<const std::string_view>(names.data(), named),
        message);
    const Number kinds(counts.kinds);
    const Number devices(counts.devices);
    const Number records(counts.records);
    const Number counted(counts.count);
    const Number exceptions(counts.exceptions);
    return queue_->push(LogLevel::WARNING, wall_ns, {message.data(), length},
                        {{"MESSAGE_ID", "driver-held-at-stop"},
                         {"CHANNEL", channel_->name},
                         {"REASON", reason},
                         {"KINDS", kinds.view()},
                         {"DEVICES", devices.view()},
                         {"RECORDS", records.view()},
                         {"COUNT", counted.view()},
                         {"EXCEPTIONS", exceptions.view()}});
}

bool EventLog::send_reload_fold(std::int64_t wall_ns, bool last) noexcept {
    if (!reload_fold_.pending) {
        return true;
    }
    if (!last && queue_ && queue_->full()) {
        return false;
    }
    if (!push_fold(reload_fold_, reload_kinds_, "reload", wall_ns) && !last) {
        return false;
    }
    reload_fold_ = {};
    reload_kinds_ = {};
    return true;
}

void EventLog::take_reload_fold(EventLog& old, std::int64_t wall_ns) noexcept {
    constexpr std::uint64_t MOST = std::numeric_limits<std::uint64_t>::max();
    const auto sum = [](std::uint64_t one, std::uint64_t other) noexcept {
        return one > MOST - other ? MOST : one + other;
    };
    // What waits already: this log's, then the old log's own from an
    // earlier reload, then what the old log holds.
    const auto merge = [&](const Fold& from, const FoldKinds& kinds) noexcept {
        if (!from.pending) {
            return;
        }
        reload_fold_.pending = true;
        reload_fold_.count = sum(reload_fold_.count, from.count);
        reload_fold_.exceptions = sum(reload_fold_.exceptions, from.exceptions);
        reload_fold_.records += from.records;
        // Devices of different configurations are not the same devices.
        reload_fold_.devices += from.devices;
        reload_fold_.kinds = 0;
        for (std::size_t kind = 0; kind < reload_kinds_.size(); ++kind) {
            reload_kinds_.at(kind) = static_cast<std::uint8_t>(
                reload_kinds_.at(kind) | kinds.at(kind));
            reload_fold_.kinds += reload_kinds_.at(kind) != 0 ? 1U : 0U;
        }
    };
    merge(old.reload_fold_, old.reload_kinds_);
    old.reload_fold_ = {};
    old.reload_kinds_ = {};
    HeldEvents held;
    if (old.limit_.next_held(held)) {
        old.fold(held);
        merge(old.fold_, old.folded_kinds_);
        old.fold_ = {};
    }
    (void)send_reload_fold(wall_ns, false);
}

void swap_in_log(std::optional<EventLog>& current,
                 std::optional<EventLog>& offered,
                 std::int64_t wall_ns) noexcept {
    if (!offered.has_value()) {
        return;
    }
    if (current.has_value()) {
        offered->carry_window(*current);
    }
    std::swap(current, offered);
    // What the old log still holds, keyed by the old configuration's
    // positions, waits in the new one, so that a reload loses no count
    // (D-314).
    if (offered.has_value()) {
        current->take_reload_fold(*offered, wall_ns);
    }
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

namespace {

// Logs `record` with `message`; a record that waited gains LAST_TIME_US,
// and FIRST_TIME_US when it stands for more than one event, each as a field
// while one is free, else in the message (D-314). `in_message`: both in the
// message, the record's fields being taken (`driver-serial-rs485`).
bool send_record(LogQueue& queue, LogLevel level, std::int64_t wall_ns,
                 std::string_view message, Record& record,
                 const RecordTiming& timing, bool in_message) noexcept {
    if (!timing.held) {
        return queue.push(level, wall_ns, message, record.fields());
    }
    const Number last(micros(timing.last_ns));
    const Number first(micros(timing.first_ns));
    const bool last_field = !in_message && !record.full();
    if (last_field) {
        record.add("LAST_TIME_US", last.view());
    }
    const bool want_first = timing.count > 1;
    const bool first_field = want_first && !in_message && !record.full();
    if (first_field) {
        record.add("FIRST_TIME_US", first.view());
    }
    if ((!want_first || first_field) && last_field) {
        return queue.push(level, wall_ns, message, record.fields());
    }
    FixedText<LOG_MAX_MESSAGE_BYTES> text;
    text.append(message).append(" (");
    if (want_first && !first_field) {
        text.append("first at ").append_number(micros(timing.first_ns));
        text.append(" us");
        if (!last_field) {
            text.append(", ");
        }
    }
    if (!last_field) {
        text.append("last at ").append_number(micros(timing.last_ns));
        text.append(" us");
    }
    text.append(")");
    return queue.push(level, wall_ns, text.view(), record.fields());
}

}  // namespace

// A summary carries the count of the events it stands for and no details:
// they were in the first record of the period, or in no record at all
// (D-148).
bool EventLog::push(std::size_t kind, std::size_t key,
                    const EventRecord& events, bool details,
                    const RecordTiming& timing, std::int64_t wall_ns) noexcept {
    if (!queue_) {
        return true;  // nothing to log into: nothing to give back
    }
    if (kind >= EXCEPTION_KINDS) {
        return push_exceptions(key, kind - EXCEPTION_KINDS, events.count,
                               timing, wall_ns);
    }
    if (kind >= DEVICE_EVENTS) {
        // EXCEPTION_KINDS bounds the place above.
        return push_channel(CHANNEL_KINDS.at(kind - DEVICE_EVENTS), events,
                            details, timing, wall_ns);
    }
    if (key >= channel_->devices.size()) {
        return true;  // no device to name
    }
    return push_device(key, static_cast<DeviceEvent>(kind), events, details,
                       timing, wall_ns);
}

bool EventLog::push_channel(ChannelEvent kind, const EventRecord& events,
                            bool details, const RecordTiming& timing,
                            std::int64_t wall_ns) noexcept {
    const Number count(events.count);
    const std::string_view reason =
        close_reason_text(static_cast<CloseReason>(events.reason));
    std::string_view message;
    std::string_view message_id;
    switch (kind) {
        case ChannelEvent::LOST:
            message = "connection lost";
            message_id = "driver-connection-lost";
            break;
        case ChannelEvent::REFUSED:
            message = "connect failed";
            message_id = "driver-connection-refused";
            break;
        case ChannelEvent::CLOSED:
            message = "connection closed by the driver";
            message_id = "driver-connection-closed";
            break;
        case ChannelEvent::SERIAL_OPENED: {
            // A summary carries the latest open's fields, with the count of
            // the opens it stands for (0.27).
            EventRecord shown = latest_open_;
            shown.count = events.count;
            return push_serial_rs485(details ? events : shown, timing, wall_ns);
        }
        default:
            return true;  // no such kind: nothing to log
    }
    Record record;
    record.add("MESSAGE_ID", message_id).add("CHANNEL", channel_->name);
    if (details) {
        record.add("REASON", reason);
    }
    record.add("COUNT", count.view());
    return send_record(*queue_, LogLevel::WARNING, wall_ns, message, record,
                       timing, false);
}

bool EventLog::push_echo_mismatch(std::string_view name,
                                  const EventRecord& events, bool details,
                                  const RecordTiming& timing,
                                  std::int64_t wall_ns) noexcept {
    const Number count(events.count);
    const Fields sent(events.echo.sent_address, events.echo.sent_value,
                      events.echo.sent_quantity);
    const Fields echoed(events.echo.echo_address, events.echo.echo_value,
                        events.echo.echo_quantity);
    Record record;
    record.add("MESSAGE_ID", "driver-write-echo-mismatch")
        .add("CHANNEL", channel_->name)
        .add("DEVICE", name);
    if (details) {
        record.add("SENT", sent.view()).add("ECHO", echoed.view());
    }
    record.add("COUNT", count.view());
    return send_record(*queue_, LogLevel::WARNING, wall_ns,
                       "write echo mismatch", record, timing, false);
}

// A dropped frame's record (DI 11.3, 0.26): RECEIVED_UNIT only when the
// frame told its unit (a TCP answer of an older transaction does not).
bool EventLog::push_stale_frame(std::string_view name,
                                const EventRecord& events, bool details,
                                const RecordTiming& timing,
                                std::int64_t wall_ns) noexcept {
    const Number count(events.count);
    const Number expected(events.expected_unit);
    const Number received(events.received_unit.value_or(0));
    Record record;
    record.add("MESSAGE_ID", "driver-stale-frame")
        .add("CHANNEL", channel_->name)
        .add("DEVICE", name);
    if (details) {
        record.add("EXPECTED_UNIT", expected.view());
        if (events.received_unit) {
            record.add("RECEIVED_UNIT", received.view());
        }
    }
    record.add("COUNT", count.view());
    return send_record(*queue_, LogLevel::WARNING, wall_ns,
                       "stale frame dropped", record, timing, false);
}

bool EventLog::push_side_effect_lost(std::string_view name,
                                     const EventRecord& events, bool details,
                                     const RecordTiming& timing,
                                     std::int64_t wall_ns) noexcept {
    const Number count(events.count);
    const Number first(events.lost.first);
    const Number last(events.lost.last);
    Record record;
    record.add("MESSAGE_ID", "driver-side-effect-lost")
        .add("CHANNEL", channel_->name)
        .add("DEVICE", name);
    if (details) {
        const std::string_view table = names_ != nullptr
                                           ? names_->of(events.lost.space)
                                           : std::string_view{};
        if (!table.empty()) {
            record.add("TABLE", table);
        }
        record.add("FIRST", first.view()).add("LAST", last.view());
    }
    record.add("COUNT", count.view());
    return send_record(*queue_, LogLevel::WARNING, wall_ns,
                       "side-effect read lost", record, timing, false);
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
                               std::uint64_t count, const RecordTiming& timing,
                               std::int64_t wall_ns) noexcept {
    if (!queue_ || device >= channel_->devices.size() ||
        slot >= EXCEPTION_SLOTS) {
        return true;  // nothing to log into or to name
    }
    const auto code =
        slot == 0 ? other_codes_[device] : static_cast<std::uint16_t>(slot);
    const CodeText text(code);
    const Number counted(count);
    Record record;
    record.add("MESSAGE_ID", "driver-device-exception")
        .add("CHANNEL", channel_->name)
        .add("DEVICE", channel_->devices[device].name)
        .add("CODE", text.view())
        .add("COUNT", counted.view());
    return send_record(*queue_, LogLevel::WARNING, wall_ns,
                       "exception answered", record, timing, false);
}

bool EventLog::push_serial_rs485(const EventRecord& events,
                                 const RecordTiming& timing,
                                 std::int64_t wall_ns) noexcept {
    const std::string_view port(port_.data(), port_length_);
    FixedText<MESSAGE_BYTES> message;
    message.append(OPENED_MESSAGE);
    if (port.size() > LOG_MAX_VALUE_BYTES) {
        message.append(": ").append(port);
    }
    const Number count(events.count);
    const Rs485& rs485 = events.rs485;
    FixedText<DELAYS_BYTES> delays;
    delays.append("before ")
        .append_number(rs485.delay_before_ms)
        .append(" ms, after ")
        .append_number(rs485.delay_after_ms)
        .append(" ms");
    // An errno is positive (POSIX).
    FixedText<ERRNO_BYTES> number;
    number.append("errno ").append_number(
        static_cast<std::uint64_t>(rs485.error));
    const std::string_view named = rs485_errno_name(rs485.error);
    Record record;
    record.add("MESSAGE_ID", "driver-serial-rs485")
        .add("CHANNEL", channel_->name)
        .add("PORT", port)
        .add("RS485", rs485_state_text(rs485.state));
    if (rs485.state == Rs485::State::ON) {
        // Eight fields, LOG_MAX_FIELDS: the two delays are one.
        record.add("RTS_ON_SEND", rs485.rts_on_send ? "1" : "0")
            .add("RTS_AFTER_SEND", rs485.rts_after_send ? "1" : "0")
            .add("DELAYS", delays.view());
    } else if (rs485.state != Rs485::State::OFF &&
               rs485.state != Rs485::State::NOT_READ) {
        // Not supported (ENOTTY, EINVAL), or a request that failed
        // otherwise: its errno, named with its text, else "errno <n>".
        record.add("ERRNO", named.empty() ? number.view() : named);
    }
    record.add("COUNT", count.view());
    // A held record's times go in the message: the record's fields are
    // taken whatever its state (D-314).
    return send_record(*queue_, LogLevel::NOTICE, wall_ns, message.view(),
                       record, timing, true);
}

bool EventLog::push_device(std::size_t device, DeviceEvent kind,
                           const EventRecord& events, bool details,
                           const RecordTiming& timing,
                           std::int64_t wall_ns) noexcept {
    const std::string_view name = channel_->devices[device].name;
    if (kind == DeviceEvent::ECHO_MISMATCH) {
        return push_echo_mismatch(name, events, details, timing, wall_ns);
    }
    if (kind == DeviceEvent::STALE_FRAME) {
        return push_stale_frame(name, events, details, timing, wall_ns);
    }
    if (kind == DeviceEvent::SIDE_EFFECT_LOST) {
        return push_side_effect_lost(name, events, details, timing, wall_ns);
    }
    const Number count(events.count);
    const Number check(events.check);
    const std::string_view text(events.text.data(),
                                std::min(events.length, events.text.size()));
    LogLevel level = LogLevel::WARNING;
    std::string_view message;
    std::string_view message_id;
    switch (kind) {
        case DeviceEvent::MISMATCH:
            message = "identity mismatch";
            message_id = "driver-identity-mismatch";
            break;
        case DeviceEvent::MATCH:
            level = LogLevel::NOTICE;
            message = "identity matched";
            message_id = "driver-identity-matched";
            break;
        case DeviceEvent::DEMOTED:
            message = "device demoted";
            message_id = "driver-device-demoted";
            break;
        case DeviceEvent::RECOVERED:
            level = LogLevel::NOTICE;
            message = "device recovered";
            message_id = "driver-device-recovered";
            break;
        case DeviceEvent::POINT_ABSENT:
            message = "points absent";
            message_id = "driver-point-absent";
            break;
        case DeviceEvent::REFUSING:
            message = "device refusing service";
            message_id = "driver-device-refusing";
            break;
        case DeviceEvent::SERVING:
            level = LogLevel::NOTICE;
            message = "device serving again";
            message_id = "driver-device-serving";
            break;
        case DeviceEvent::TEXT_OVER_BOUND:
            message = "decoded text over the device's bound";
            message_id = "driver-text-over-bound";
            break;
        case DeviceEvent::RESTART:
            message = "device restart";
            message_id = "driver-device-restart";
            break;
        case DeviceEvent::SAMPLE_KIND:
            message = "sample of another kind than the raw type";
            message_id = "driver-sample-kind";
            break;
        default:
            return true;  // no such kind: nothing to log
    }
    Record record;
    record.add("MESSAGE_ID", message_id)
        .add("CHANNEL", channel_->name)
        .add("DEVICE", name);
    if (kind == DeviceEvent::TEXT_OVER_BOUND) {
        // Once per device: the bound in BOUND, and no COUNT (DI 5.1, D-238).
        record.add("BOUND", check.view());
        return send_record(*queue_, level, wall_ns, message, record, timing,
                           false);
    }
    if (kind == DeviceEvent::SAMPLE_KIND) {
        // Once per device, the first one: its point, the sample's kind and
        // the point's raw type, and no COUNT (DI 5.1, D-376).
        const auto& points = channel_->devices[device].points;
        if (details && events.check < points.size()) {
            const CompiledPoint& point = points[events.check];
            record.add("POINT", point.name)
                .add("KIND", raw_kind_text(events.reason))
                .add("RAW_TYPE", raw_kind_text(static_cast<std::uint8_t>(
                                     point.rules.raw_kind)));
        }
        return send_record(*queue_, level, wall_ns, message, record, timing,
                           false);
    }
    if (details && kind == DeviceEvent::MISMATCH) {
        record.add("REASON", reason_text(events.reason))
            .add("CHECK", check.view())
            .add("VALUE", text);
    } else if (details && kind == DeviceEvent::MATCH) {
        record.add("IDENTITY", text);
    } else if (details && kind == DeviceEvent::POINT_ABSENT) {
        record.add("POINTS", check.view());
    }
    record.add("COUNT", count.view());
    return send_record(*queue_, level, wall_ns, message, record, timing, false);
}

}  // namespace scada::driver::detail
