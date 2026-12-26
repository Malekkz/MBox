#ifndef SCADA_DRIVER_TIMING_H
#define SCADA_DRIVER_TIMING_H

// Deadlines of one exchange (driver interface contract 7.1, 7.2; CS 4.11).
// A request has timed out when no byte of its answer arrived by the end of
// the request on the wire plus `timeout`; once the first byte is in, the
// rest must arrive within the frame time of the longest answer the request
// allows plus a margin (on `rtu_over_tcp`, within the request's time-out
// if that is longer, D-372). Pure functions of the line's character
// format.

#include "scada/common/realtime.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace scada::driver {

inline constexpr std::int64_t NS_PER_SECOND = 1'000'000'000;

// The least margin, which covers the buffering of USB adapters (7.1).
inline constexpr std::int64_t MIN_MARGIN_NS = 20'000'000;

// The bits of an 8N1 character: start, 8 data, stop.
inline constexpr std::uint8_t BITS_8N1 = 10;

// A line's character format. A bit rate of 0 is a stream (TCP): no line
// time.
struct LineTiming {
    std::uint32_t bit_rate = 0;
    std::uint8_t bits_per_char = BITS_8N1;  // start, data, parity, stop
    // CS `turnaround`: silence on top of the 3.5 characters before the next
    // request, from the last byte received.
    std::int64_t turnaround_ns = 0;
};

// The bits of one character: 1 start bit, the data bits, a parity bit if
// any, the stop bits (7.1).
[[nodiscard]] constexpr std::uint8_t bits_per_char(
    std::uint8_t data_bits, bool parity, std::uint8_t stop_bits) noexcept {
    return static_cast<std::uint8_t>(1 + data_bits + (parity ? 1 : 0) +
                                     stop_bits);
}

// The time `bytes` take on the line, rounded up to the nanosecond; 0 on a
// stream. Saturates for any size.
SCADA_RT [[nodiscard]] constexpr std::int64_t frame_time_ns(
    const LineTiming& line, std::size_t bytes) noexcept {
    if (line.bit_rate == 0) {
        return 0;
    }
    const std::uint64_t bits =
        static_cast<std::uint64_t>(bytes) * line.bits_per_char;
    constexpr auto MAX =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (bits > MAX / NS_PER_SECOND) {
        return std::numeric_limits<std::int64_t>::max();
    }
    const std::uint64_t scaled = bits * NS_PER_SECOND;
    return static_cast<std::int64_t>((scaled + line.bit_rate - 1) /
                                     line.bit_rate);
}

// 3.5 characters at the line's rate, or 20 ms, whichever is larger (7.1);
// also the quiet time of a serial line after a timeout or a broken answer
// (7.2).
SCADA_RT [[nodiscard]] constexpr std::int64_t margin_ns(
    const LineTiming& line) noexcept {
    // 3.5 characters = 7 half characters.
    constexpr std::size_t HALF_CHARS = 7;
    const std::int64_t seven_halves =
        line.bit_rate == 0
            ? 0
            : frame_time_ns(LineTiming{.bit_rate = line.bit_rate * 2,
                                       .bits_per_char = line.bits_per_char,
                                       .turnaround_ns = 0},
                            HALF_CHARS);
    return std::max(seven_halves, MIN_MARGIN_NS);
}

// Above this bit rate the silence between serial frames is fixed rather
// than 3.5 characters (the serial line rule of the Modbus protocol): the
// characters become too short for a receiver's timer.
inline constexpr std::uint32_t FIXED_GAP_ABOVE_BIT_RATE = 19'200;
inline constexpr std::int64_t FIXED_GAP_NS = 1'750'000;  // 1.75 ms

// The silence a serial line keeps before the next request, from the last
// byte received (7.2): 3.5 characters at the line's rate, and at least
// 1.75 ms above 19,200 bit/s, plus CS `turnaround`, with no 20 ms floor
// (`margin_ns` has the floor of a quiet time after a failure); 0 on a
// stream (review G2).
SCADA_RT [[nodiscard]] constexpr std::int64_t inter_frame_gap_ns(
    const LineTiming& line) noexcept {
    constexpr std::size_t HALF_CHARS = 7;
    if (line.bit_rate == 0) {
        return 0;
    }
    std::int64_t gap =
        frame_time_ns(LineTiming{.bit_rate = line.bit_rate * 2,
                                 .bits_per_char = line.bits_per_char,
                                 .turnaround_ns = 0},
                      HALF_CHARS);
    if (line.bit_rate > FIXED_GAP_ABOVE_BIT_RATE) {
        gap = std::max(gap, FIXED_GAP_NS);
    }
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    return gap > MAX - line.turnaround_ns ? MAX : gap + line.turnaround_ns;
}

// The quiet time of a serial line after a time-out or a broken answer:
// the margin (at least 20 ms), and never less than the silence after an
// answer, `turnaround` included (7.2; review H2).
SCADA_RT [[nodiscard]] constexpr std::int64_t quiet_time_ns(
    const LineTiming& line) noexcept {
    return std::max(margin_ns(line), inter_frame_gap_ns(line));
}

namespace detail {
// left + right, clamped to the range of std::int64_t either way (Q13).
[[nodiscard]] constexpr std::int64_t saturating_add(
    std::int64_t left, std::int64_t right) noexcept {
    constexpr std::int64_t MAX = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t MIN = std::numeric_limits<std::int64_t>::min();
    if (right >= 0) {
        return left > MAX - right ? MAX : left + right;
    }
    return left < MIN - right ? MIN : left + right;
}
}  // namespace detail

// The deadline of the first byte of the answer to a request of
// `request_bytes` sent at `sent_ns`: the end of the request on the wire
// plus `timeout_ns`.
SCADA_RT [[nodiscard]] constexpr std::int64_t first_byte_deadline_ns(
    const LineTiming& line, std::int64_t sent_ns, std::size_t request_bytes,
    std::int64_t timeout_ns) noexcept {
    return detail::saturating_add(
        detail::saturating_add(sent_ns, frame_time_ns(line, request_bytes)),
        timeout_ns);
}

// The deadline of the whole answer once its first byte arrived at
// `first_byte_ns`: the frame time of the longest answer the request allows
// (`EncodeResult::expected_max`) plus the margin, or `forwarded_timeout_ns`
// if that is longer. A channel whose gateway forwards a serial line's
// answer as it arrives, in pieces (`rtu_over_tcp`), passes the request's
// time-out there; every other channel passes 0 (7.1; D-372).
SCADA_RT [[nodiscard]] constexpr std::int64_t answer_deadline_ns(
    const LineTiming& line, std::int64_t first_byte_ns,
    std::size_t expected_max, std::int64_t forwarded_timeout_ns = 0) noexcept {
    const std::int64_t rest = detail::saturating_add(
        frame_time_ns(line, expected_max), margin_ns(line));
    return detail::saturating_add(first_byte_ns,
                                  std::max(rest, forwarded_timeout_ns));
}

}  // namespace scada::driver

#endif  // SCADA_DRIVER_TIMING_H
