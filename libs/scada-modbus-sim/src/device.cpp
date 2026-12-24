#include "scada/modbus_sim/device.h"

#include "scada/modbus_sim/frame.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace scada::modbus_sim {

namespace {

constexpr std::size_t OVERSIZE_BYTES = 300;
constexpr std::uint8_t OVERSIZE_LENGTH = 254;
// RTU: a byte count past any answer's (D-288).
constexpr std::uint8_t OVERSIZE_COUNT = 255;
constexpr std::uint16_t VALUE_MASK = 0xFFFFU;
// The low bytes of the header's protocol id and length.
constexpr std::size_t PROTOCOL_LOW = 3;
constexpr std::size_t LENGTH_LOW = 5;
// A read answer's byte count (MBAP, unit id and function before it).
constexpr std::size_t BYTE_COUNT_AT = 8;

// Takes the last data byte off a read answer and lowers its byte count and
// header length to match: a frame whole in itself, of the wrong size for
// its request. An exception answer is left as it is.
void shorten(std::vector<std::byte>& frame) {
    if (frame.size() <= BYTE_COUNT_AT + 1) {
        return;
    }
    frame.pop_back();
    frame[BYTE_COUNT_AT] = static_cast<std::byte>(
        std::to_integer<unsigned>(frame[BYTE_COUNT_AT]) - 1U);
    frame[LENGTH_LOW] = static_cast<std::byte>(
        std::to_integer<unsigned>(frame[LENGTH_LOW]) - 1U);
}

// A reply that writes no frame.
Reply nothing(Reply::Kind kind) {
    Reply reply;
    reply.kind = kind;
    return reply;
}

bool bit_table(Table table) noexcept {
    return table == Table::COIL || table == Table::DISCRETE;
}

// Takes the last byte off a write's echo and lowers its header length to
// match: a frame whole in itself, of the wrong size for its request.
void shorten_echo(std::vector<std::byte>& frame) {
    if (frame.size() <= MBAP_BYTES + 1) {
        return;
    }
    frame.pop_back();
    frame[LENGTH_LOW] = static_cast<std::byte>(
        std::to_integer<unsigned>(frame[LENGTH_LOW]) - 1U);
}

// Where a write's echo holds its address, and its value (5, 6) or
// quantity (15, 16): after the header and the function.
constexpr std::size_t ECHO_ADDRESS_AT = MBAP_BYTES + 1;
constexpr std::size_t ECHO_VALUE_AT = MBAP_BYTES + 3;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned BYTE_MASK = 0xFFU;

// Adds one to the big-endian 16-bit field of `frame` at `offset` (wrapping): an
// echo of another address, value or quantity than the request's.
void raise_echo_field(std::vector<std::byte>& frame, std::size_t offset) {
    if (frame.size() < offset + 2) {
        return;
    }
    const auto field = static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(frame[offset]) << BYTE_BITS) |
        std::to_integer<unsigned>(frame[offset + 1]));
    const auto raised = static_cast<std::uint16_t>(field + 1U);
    frame[offset] = static_cast<std::byte>(raised >> BYTE_BITS);
    frame[offset + 1] = static_cast<std::byte>(raised & BYTE_MASK);
}

// The table a write function writes: coils for 5 and 15, holding
// registers for 6 and 16.
Table written_table(std::uint8_t function) noexcept {
    return function == WRITE_COIL || function == WRITE_COILS ? Table::COIL
                                                             : Table::HOLDING;
}

}  // namespace

void Device::set(Table table, std::uint16_t address,
                 std::span<const std::uint16_t> values) {
    for (std::size_t index = 0; index < values.size(); ++index) {
        const Key key{table, static_cast<std::uint16_t>(address + index)};
        std::uint16_t value = values[index];
        if (bit_table(table)) {
            value = value != 0 ? 1 : 0;
        }
        values_[key] = value;
        first_values_.try_emplace(key, value);
        ramps_.erase(key);
        std::erase_if(cleared_, [&key](const auto& entry) {
            return entry.second == key;
        });
    }
}

void Device::ramp(Table table, std::uint16_t address, std::uint16_t step,
                  std::uint32_t period_ms) {
    const Key key{table, address};
    ramps_[key] = Ramp{.step = step, .period_ms = std::max(period_ms, 1U)};
    values_.try_emplace(key, 0);
}

void Device::restart(std::int64_t now_ms, std::uint32_t silent_ms) {
    values_ = first_values_;
    for (const auto& [key, ramp] : ramps_) {
        values_.try_emplace(key, 0);
    }
    cleared_.clear();
    late_.clear();
    silent_until_ms_ = now_ms + silent_ms;
}

std::optional<Fault> Device::take_fault(const Request& request,
                                        std::int64_t now_ms) {
    const std::uint32_t last = std::uint32_t{request.address} +
                               std::max<std::uint16_t>(request.quantity, 1) - 1;
    for (auto fault = faults_.begin(); fault != faults_.end(); ++fault) {
        if (fault->function != 0 && fault->function != request.function) {
            continue;
        }
        if (const auto& span = fault->addresses;
            span.has_value() &&
            (last < span->first || request.address > span->second)) {
            continue;
        }
        if (fault->kind == Fault::Kind::MAX_QUANTITY &&
            request.quantity <= fault->value) {
            continue;
        }
        if (fault->kind == Fault::Kind::MIN_INTERVAL &&
            (!last_request_ms_ ||
             now_ms - *last_request_ms_ >= std::int64_t{fault->value})) {
            continue;
        }
        if (fault->after > 0) {
            --fault->after;  // this one passes untouched
            continue;
        }
        Fault taken = *fault;
        if (const std::optional<std::uint32_t> times = fault->times;
            times.has_value()) {
            if (*times <= 1) {
                faults_.erase(fault);
            } else {
                fault->times = *times - 1;
            }
        }
        return taken;
    }
    return std::nullopt;
}

bool Device::in_range(Range::Kind kind, Table table,
                      std::uint16_t address) const noexcept {
    return std::any_of(ranges_.begin(), ranges_.end(), [&](const Range& range) {
        return range.kind == kind && range.table == table &&
               address >= range.first && address <= range.last;
    });
}

std::optional<std::uint8_t> Device::read(const Request& request,
                                         std::uint64_t client,
                                         std::int64_t now_ms,
                                         std::vector<std::uint16_t>& values) {
    if (!quantity_allowed(request)) {
        return ILLEGAL_VALUE;
    }
    const Table table = table_of(request.function);
    const std::uint32_t last =
        std::uint32_t{request.address} + request.quantity - 1;
    // A read that splits a value (DI 14, item 6): it covers part of an
    // atomic range.
    for (const Range& range : ranges_) {
        if (range.kind == Range::Kind::ATOMIC && range.table == table &&
            request.address <= range.last && last >= range.first &&
            (request.address > range.first || last < range.last)) {
            return ILLEGAL_VALUE;
        }
    }
    values.clear();
    values.reserve(request.quantity);
    for (std::uint32_t address = request.address; address <= last; ++address) {
        const Key key{table, static_cast<std::uint16_t>(address)};
        if (in_range(Range::Kind::WRITE_ONLY, table, key.second)) {
            return ILLEGAL_ADDRESS;
        }
        const auto found = values_.find(key);
        if (found == values_.end()) {
            if (gap_ == Gap::ILLEGAL) {
                return ILLEGAL_ADDRESS;
            }
            values.push_back(
                gap_ == Gap::SENTINEL && !bit_table(table) ? sentinel_ : 0);
            continue;
        }
        std::uint16_t value = found->second;
        if (const auto ramp = ramps_.find(key); ramp != ramps_.end()) {
            value = static_cast<std::uint16_t>(
                (now_ms / ramp->second.period_ms) * ramp->second.step &
                VALUE_MASK);
        }
        if (in_range(Range::Kind::SIDE_EFFECT, table, key.second)) {
            // Read once per client, then clear for that client (item 7).
            if (!cleared_.insert({client, key}).second) {
                value = 0;
            }
        }
        values.push_back(value);
    }
    return std::nullopt;
}

Reply Device::answer(const Request& request, const Fault* fault,
                     std::uint64_t client, std::int64_t now_ms) {
    if (is_write(request.function)) {
        return answer_write(request, fault, now_ms);
    }
    Reply reply;
    Request echoed = request;
    if (fault != nullptr) {
        switch (fault->kind) {
            case Fault::Kind::EXCEPTION:
                append_exception(reply.frame, request,
                                 static_cast<std::uint8_t>(fault->value));
                reply.delay_ms = fault->late_ms;
                return reply;
            case Fault::Kind::MAX_QUANTITY:
                append_exception(reply.frame, request, ILLEGAL_VALUE);
                return reply;
            case Fault::Kind::MIN_INTERVAL:
                append_exception(reply.frame, request, SERVER_BUSY);
                return reply;
            case Fault::Kind::BROKEN:
                append_exception(reply.frame, request, SERVER_BUSY);
                reply.frame[PROTOCOL_LOW] = std::byte{1};  // protocol id 1
                reply.mark = Reply::Mark::BROKEN;
                return reply;
            case Fault::Kind::OVERSIZE:
                reply.frame.assign(OVERSIZE_BYTES, std::byte{0});
                reply.frame[LENGTH_LOW] = std::byte{OVERSIZE_LENGTH};
                reply.mark = Reply::Mark::OVERSIZE;
                return reply;
            case Fault::Kind::NOISE:
                reply.noise = fault->value;
                reply.noise_byte = fault->noise_byte;
                break;
            case Fault::Kind::SPLIT:
                reply.piece = fault->piece;
                reply.piece_gap_ms = fault->value;
                break;
            case Fault::Kind::OTHER_TID:
                ++echoed.transaction_id;
                break;
            case Fault::Kind::OTHER_UNIT:
                ++echoed.unit_id;
                break;
            case Fault::Kind::DELAY:
                reply.delay_ms = fault->value;
                break;
            case Fault::Kind::SHORT:
            case Fault::Kind::SILENT:
            case Fault::Kind::CLOSE:
            case Fault::Kind::IGNORE:
            case Fault::Kind::CLAMP:
            case Fault::Kind::APPLY_LATE:
            case Fault::Kind::ECHO_ADDRESS:
            case Fault::Kind::ECHO_VALUE:
                break;
        }
    }
    std::vector<std::uint16_t> values;
    if (const std::optional<std::uint8_t> refused =
            read(request, client, now_ms, values)) {
        append_exception(reply.frame, echoed, *refused);
        return reply;
    }
    append_read_answer(reply.frame, echoed, values);
    if (fault != nullptr && fault->kind == Fault::Kind::SHORT) {
        shorten(reply.frame);
    }
    return reply;
}

Reply Device::answer_write(const Request& request, const Fault* fault,
                           std::int64_t now_ms) {
    Reply reply;
    Request echoed = request;
    const Fault::Kind kind =
        fault != nullptr ? fault->kind : Fault::Kind::SILENT;
    if (fault != nullptr) {
        switch (kind) {
            case Fault::Kind::EXCEPTION:
                append_exception(reply.frame, request,
                                 static_cast<std::uint8_t>(fault->value));
                reply.delay_ms = fault->late_ms;
                return reply;
            case Fault::Kind::MAX_QUANTITY:
                append_exception(reply.frame, request, ILLEGAL_VALUE);
                return reply;
            case Fault::Kind::MIN_INTERVAL:
                append_exception(reply.frame, request, SERVER_BUSY);
                return reply;
            case Fault::Kind::BROKEN:
                append_exception(reply.frame, request, SERVER_BUSY);
                reply.frame[PROTOCOL_LOW] = std::byte{1};  // protocol id 1
                reply.mark = Reply::Mark::BROKEN;
                return reply;
            case Fault::Kind::OVERSIZE:
                reply.frame.assign(OVERSIZE_BYTES, std::byte{0});
                reply.frame[LENGTH_LOW] = std::byte{OVERSIZE_LENGTH};
                reply.mark = Reply::Mark::OVERSIZE;
                return reply;
            case Fault::Kind::NOISE:
                reply.noise = fault->value;
                reply.noise_byte = fault->noise_byte;
                break;
            case Fault::Kind::SPLIT:
                reply.piece = fault->piece;
                reply.piece_gap_ms = fault->value;
                break;
            case Fault::Kind::OTHER_TID:
                ++echoed.transaction_id;
                break;
            case Fault::Kind::OTHER_UNIT:
                ++echoed.unit_id;
                break;
            case Fault::Kind::DELAY:
                reply.delay_ms = fault->value;
                break;
            default:
                break;
        }
    }
    std::optional<std::vector<std::uint16_t>> values = write_values(request);
    if (!values) {
        append_exception(reply.frame, echoed, ILLEGAL_VALUE);
        return reply;
    }
    const Table table = written_table(request.function);
    const std::uint32_t last =
        std::uint32_t{request.address} + request.quantity - 1;
    // A write of the wrong quantity (DI 14, item 6): it covers part of an
    // atomic range.
    for (const Range& range : ranges_) {
        if (range.kind == Range::Kind::ATOMIC && range.table == table &&
            request.address <= range.last && last >= range.first &&
            (request.address > range.first || last < range.last)) {
            append_exception(reply.frame, echoed, ILLEGAL_VALUE);
            return reply;
        }
    }
    for (std::uint32_t address = request.address; address <= last; ++address) {
        const Key key{table, static_cast<std::uint16_t>(address)};
        if (gap_ == Gap::ILLEGAL && !values_.contains(key) &&
            !in_range(Range::Kind::WRITE_ONLY, table, key.second)) {
            append_exception(reply.frame, echoed, ILLEGAL_ADDRESS);
            return reply;
        }
    }
    if (kind == Fault::Kind::CLAMP && !bit_table(table)) {
        for (std::uint16_t& value : *values) {
            value = static_cast<std::uint16_t>(
                std::clamp<std::uint32_t>(value, fault->low, fault->value));
        }
    }
    for (std::uint32_t address = request.address; address <= last; ++address) {
        ++writes_[Key{table, static_cast<std::uint16_t>(address)}];
    }
    if (kind == Fault::Kind::APPLY_LATE) {
        late_.push_back(LateWrite{.due_ms = now_ms + fault->value,
                                  .table = table,
                                  .address = request.address,
                                  .values = std::move(*values)});
    } else if (kind != Fault::Kind::IGNORE) {
        set(table, request.address, *values);
    }
    append_write_answer(reply.frame, echoed);
    if (kind == Fault::Kind::SHORT) {
        shorten_echo(reply.frame);
    } else if (kind == Fault::Kind::ECHO_ADDRESS) {
        raise_echo_field(reply.frame, ECHO_ADDRESS_AT);
    } else if (kind == Fault::Kind::ECHO_VALUE) {
        raise_echo_field(reply.frame, ECHO_VALUE_AT);
    }
    return reply;
}

void Device::apply_due(std::int64_t now_ms) {
    for (auto late = late_.begin(); late != late_.end();) {
        if (late->due_ms <= now_ms) {
            set(late->table, late->address, late->values);
            late = late_.erase(late);
        } else {
            ++late;
        }
    }
}

std::uint32_t Device::writes(Table table, std::uint16_t address) const {
    const auto found = writes_.find(Key{table, address});
    return found == writes_.end() ? 0 : found->second;
}

Reply Device::reply(const Request& request, std::uint64_t client,
                    std::int64_t now_ms) {
    apply_due(now_ms);
    if (now_ms < silent_until_ms_) {
        return nothing(Reply::Kind::SILENT);
    }
    const std::optional<Fault> fault = take_fault(request, now_ms);
    last_request_ms_ = now_ms;
    if (fault && fault->kind == Fault::Kind::SILENT) {
        return nothing(Reply::Kind::SILENT);
    }
    if (fault && fault->kind == Fault::Kind::CLOSE) {
        return nothing(Reply::Kind::CLOSE);
    }
    return answer(request, fault ? &*fault : nullptr, client, now_ms);
}

Reply Device::unsupported(const Request& request, std::int64_t now_ms) const {
    if (now_ms < silent_until_ms_) {
        return nothing(Reply::Kind::SILENT);
    }
    Reply reply;
    append_exception(reply.frame, request, ILLEGAL_FUNCTION);
    return reply;
}

std::vector<std::byte> wire_bytes(const Reply& reply, const Request& request,
                                  Framing framing) {
    std::vector<std::byte> out(reply.noise, std::byte{reply.noise_byte});
    if (framing == Framing::TCP) {
        out.insert(out.end(), reply.frame.begin(), reply.frame.end());
        return out;
    }
    if (reply.mark == Reply::Mark::OVERSIZE) {
        out.push_back(std::byte{request.unit_id});
        out.push_back(std::byte{request.function});
        out.push_back(std::byte{OVERSIZE_COUNT});
        out.resize(reply.noise + OVERSIZE_BYTES, std::byte{0});
        return out;
    }
    const std::vector<std::byte> frame =
        to_rtu(reply.frame, reply.mark == Reply::Mark::BROKEN);
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

}  // namespace scada::modbus_sim
