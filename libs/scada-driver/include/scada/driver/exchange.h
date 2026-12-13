#ifndef SCADA_DRIVER_EXCHANGE_H
#define SCADA_DRIVER_EXCHANGE_H

// The run-time objects a protocol is handed during one exchange (driver
// interface contract 2.2, 3.1): the connection's state, the attempt record,
// the device's mutable protocol state, the transmit buffer and the sample
// sink. All are owned by the framework; a protocol keeps no pointer or
// reference to one beyond the call that passed it.

#include "scada/common/realtime.h"
#include "scada/driver/sample_processing.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::driver {

// Per connection: the transaction counter, reset at each connect (3.1).
// Written by the channel's worker only.
class ChannelState {
public:
    // Returns the next transaction id of this connection. Ids wrap at 2^32;
    // a protocol keeps as many bits as its frame has.
    SCADA_RT std::uint32_t take_transaction_id() noexcept {
        return next_transaction_id_++;
    }

    // Called by the framework at each connect of its own. A connection kept
    // across a generation change keeps its counter (D-226), so that no id
    // of an earlier request is used again on it.
    void reset() noexcept { next_transaction_id_ = 0; }

private:
    std::uint32_t next_transaction_id_ = 0;
};

// How frames are carried on the channel (2.2, 7.2, 7.3): what `frame_state`
// looks for at the start of an answer.
enum class Framing : std::uint8_t {
    STREAM = 1,          // `tcp`: a header with a transaction id
    SERIAL,              // a serial line: the frame alone (RTU)
    SERIAL_OVER_STREAM,  // `rtu_over_tcp`: serial frames over a stream
};

// The bytes of an attempt that a protocol keeps for itself.
inline constexpr std::size_t ATTEMPT_PROTOCOL_BYTES = 16;

// The worker's record of one attempt of a request: every attempt, a retry
// included, has its own transaction id; the planned request stays
// immutable (2.2). The worker sets `framing` from the channel's transport;
// `encode` may record in `protocol` what the answer must echo (a write's
// function, address and quantity, annex A), which `frame_state` and
// `decode` read back. The area is bytes with an alignment of 1: a protocol
// copies a value in and out as bytes (std::bit_cast to or from a byte
// array, then std::copy), never through a cast pointer.
// Nothing in it allocates.
struct Attempt {
    std::uint32_t transaction_id = 0;
    Framing framing = Framing::STREAM;
    std::array<std::byte, ATTEMPT_PROTOCOL_BYTES> protocol{};
    // For a WRITE Request: the raw value this attempt writes, `width` bits
    // of `pattern` (a step's fixed pattern, or the order's value converted
    // by 8.4). The framework sets it; 0 bits for a read (D-180).
    std::uint64_t write_pattern = 0;
    std::uint8_t write_width = 0;
};

// What a write sent and what its answer echoed, for the record of an
// echo that does not match (DecodeResult::Kind::ECHO_MISMATCH; DI 0.20,
// D-285): the first unit's address, the value (one unit) and the units.
struct WriteEcho {
    std::uint32_t sent_address = 0;
    std::uint32_t sent_value = 0;
    std::uint32_t sent_quantity = 0;
    std::uint32_t echo_address = 0;
    std::uint32_t echo_value = 0;
    std::uint32_t echo_quantity = 0;
};

// A device's mutable protocol state, owned by the framework's Device and
// written only by the channel's worker (3.1). Later protocols add room
// here.
struct DeviceState {
    bool session_open = false;
    // Filled by `decode` before it returns ECHO_MISMATCH; read by the
    // framework for the log record, at once.
    WriteEcho echo{};
};

// The buffer encode writes a request into, sized by the framework at
// configure from the device's `max_frame_bytes` (2.8).
struct TxBuffer {
    std::span<std::byte> bytes;
};

// One raw sample decode delivers for a point of the request (5.1).
struct DeliveredSample {
    std::uint32_t point = 0;  // index of the point in its device
    RawSample sample{};
};

// Where decode delivers its samples: a buffer of the framework sized at
// configure for the request with the most points, so that delivery never
// allocates. A sample beyond the capacity is counted, not stored (a
// protocol that delivers more samples than its request has points is at
// fault).
//
// Beside it, the channel's decode text buffer (2.2): a protocol that turns
// an answer's bytes into text that is not a view of the frame writes the
// text there and points the STRING sample at it. The buffer is empty on a
// channel whose devices all keep the default decoded-text bound.
class SampleSink {
public:
    explicit SampleSink(std::span<DeliveredSample> storage,
                        std::span<std::byte> text = {}) noexcept
        : storage_(storage), text_(text) {}

    // Adds one sample; false when the sink is full (counted in `dropped`).
    SCADA_RT bool add(std::uint32_t point, const RawSample& sample) noexcept {
        if (size_ == storage_.size()) {
            ++dropped_;
            return false;
        }
        storage_[size_] = DeliveredSample{.point = point, .sample = sample};
        ++size_;
        return true;
    }

    // The free rest of the text buffer (2.2). Called again for each sample:
    // text already written is never moved or overwritten within the answer.
    SCADA_RT [[nodiscard]] std::span<std::byte> text_buffer() noexcept {
        return text_.subspan(text_used_);
    }

    // Marks the first `bytes` of text_buffer() used. More than its free
    // part is a protocol fault: clamped to the free part and counted
    // (`text_faults`), so the framework never reads past the buffer; the
    // text from the first fault on is not trusted (`text_fault_at`).
    SCADA_RT void text_used(std::size_t bytes) noexcept {
        const std::size_t free = text_.size() - text_used_;
        if (bytes > free) {
            if (text_faults_ == 0) {
                fault_at_ = text_used_;
            }
            ++text_faults_;
            bytes = free;
        }
        text_used_ += bytes;
    }

    // The device dropped events, or the protocol's buffer overflowed (5.7).
    SCADA_RT void events_lost() noexcept { events_lost_ = true; }

    // Empties the sink for the next answer. The text buffer's used count is
    // reset; its bytes are not zeroed (2.2).
    SCADA_RT void clear() noexcept {
        size_ = 0;
        dropped_ = 0;
        events_lost_ = false;
        text_used_ = 0;
        text_faults_ = 0;
    }

    // The samples delivered since the last clear, in order.
    [[nodiscard]] std::span<const DeliveredSample> samples() const noexcept {
        return storage_.first(size_);
    }

    [[nodiscard]] std::size_t dropped() const noexcept { return dropped_; }
    [[nodiscard]] bool lost_events() const noexcept { return events_lost_; }
    // The used part of the text buffer: where a STRING sample's bytes may
    // point besides its frame (5.1).
    [[nodiscard]] std::span<const std::byte> used_text() const noexcept {
        return text_.first(text_used_);
    }
    // The `text_used` calls past the free part since the last clear, and
    // where in the buffer the first of them began: a STRING sample whose
    // text starts there or later is DEVICE_INVALID (2.2).
    [[nodiscard]] std::size_t text_faults() const noexcept {
        return text_faults_;
    }
    [[nodiscard]] std::size_t text_fault_at() const noexcept {
        return fault_at_;
    }

private:
    std::span<DeliveredSample> storage_;
    std::span<std::byte> text_;
    std::size_t text_used_ = 0;
    std::size_t text_faults_ = 0;
    std::size_t fault_at_ = 0;
    std::size_t size_ = 0;
    std::size_t dropped_ = 0;
    bool events_lost_ = false;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_EXCHANGE_H
