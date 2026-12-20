#ifndef SCADA_IO_SIM_STATE_H
#define SCADA_IO_SIM_STATE_H

// The layout of the `scada-io` simulator's shared state (driver interface
// contract 14, D-307, D-309): a file that the control tool `scada-io-sim`
// creates, and that `scada-io`, its stop step `scada-io-safe` and the tool
// map. It is test infrastructure: no installed unit names it.
//
// The file is, in order: one `SimHeader`, `channel_count` `SimChannel`s,
// `line_count` `SimLine`s, then `channel_count` report rings of
// `ring_slots` `SimReport`s each. The structures are laid out with no
// padding (section 9 of the coding standard). Only `sim_state.cpp` touches
// the mapping; this header gives the layout and the checks that do not.

#include "scada/common/status.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace scada::io::sim {

// "SCADAIOS" in the file's first eight bytes, little-endian or not: the
// value is compared as a number written by the same build.
inline constexpr std::uint64_t SIM_MAGIC = 0x534f4941'44414353ULL;
inline constexpr std::uint32_t SIM_LAYOUT_VERSION = 1;

// Bounds of the counts a header may give, which keep the file's size well
// inside `std::uint64_t` and a mapping's reach. DI 14 asks for at least
// 300 devices, one line each.
inline constexpr std::uint32_t SIM_MAX_CHANNELS = 256;
inline constexpr std::uint32_t SIM_MAX_LINES = 4096;
inline constexpr std::uint32_t SIM_MAX_RING_SLOTS = 65536;

// A channel's name or a line's key: 1 to 31 printable bytes, NUL-padded.
inline constexpr std::size_t SIM_TEXT_BYTES = 32;
using SimText = std::array<char, SIM_TEXT_BYTES>;

// Values of `SimChannel::open_fault`.
inline constexpr std::uint32_t SIM_OPEN_OK = 0;
inline constexpr std::uint32_t SIM_OPEN_FAILED = 1;
inline constexpr std::uint32_t SIM_OPEN_ABSENT = 2;

// Values of `SimLine::write_mode`.
inline constexpr std::uint32_t SIM_WRITE_APPLY = 0;
inline constexpr std::uint32_t SIM_WRITE_REFUSE = 1;

// Values of `SimReport::call` and indexes of `SimChannel::delay_ms`.
inline constexpr std::uint32_t SIM_CALL_READ = 0;
inline constexpr std::uint32_t SIM_CALL_WRITE = 1;
inline constexpr std::uint32_t SIM_CALL_SAFE = 2;
inline constexpr std::uint32_t SIM_CALLS = 3;

// Written once by the tool when it creates the file; `magic` last, with
// release, so that a reader that loads it with acquire sees the rest.
struct SimHeader {
    std::uint64_t magic;
    std::uint64_t size;  // bytes, the file's exact size
    std::uint32_t layout_version;
    std::uint32_t owner_uid;  // the uid the tool ran as at create
    std::uint32_t channel_count;
    std::uint32_t line_count;
    std::uint32_t ring_slots;  // per channel
    std::uint32_t reserved;    // 0
};

// One channel. `name`, `first_line` and `line_count` are written at create
// only; the rest is the control tool's settings and the ring's position.
struct SimChannel {
    SimText name;
    std::uint32_t first_line;  // index into the lines
    std::uint32_t line_count;
    std::uint32_t open_fault;    // SIM_OPEN_*
    std::uint32_t calls_failed;  // 0 or 1: every call answers FAILED
    std::array<std::uint32_t, SIM_CALLS> delay_ms;  // per call, 0 for none
    std::uint32_t reserved;                         // 0
    std::uint64_t written;  // the ring's count of writes kept
    std::uint64_t dropped;  // writes not kept: the ring was full
};

// One line. `key` is written at create only.
struct SimLine {
    SimText key;
    std::uint64_t input_bits;  // the set input's value, a double's bits
    std::uint32_t input_set;   // 0 or 1: `input_bits` replaces the profile
    std::uint32_t write_mode;  // SIM_WRITE_*
    std::uint32_t level;       // 0 or 1, the level last written
    std::uint32_t level_set;   // 0 until a write since create
};

// One write in a channel's ring. `seq` is stored last, with release: the
// write's number in the ring plus one, so that 0 is a slot never written.
struct SimReport {
    std::int64_t time_ns;  // CLOCK_MONOTONIC
    std::uint32_t line;    // index within the channel
    std::uint32_t call;    // SIM_CALL_WRITE or SIM_CALL_SAFE
    std::uint32_t value;   // 0 or 1
    std::uint32_t reserved;
    std::uint64_t seq;
};

// The counts a state is made of.
struct SimCounts {
    std::uint32_t channels = 0;
    std::uint32_t lines = 0;
    std::uint32_t ring_slots = 0;
};

// The file's size in bytes for `counts`, or 0 if a count is 0 or above its
// bound (SIM_MAX_*).
[[nodiscard]] std::uint64_t sim_size(const SimCounts& counts) noexcept;

// Offsets of the parts of a file of `counts`, which must be in bounds.
[[nodiscard]] std::uint64_t sim_channels_offset() noexcept;
[[nodiscard]] std::uint64_t sim_lines_offset(const SimCounts& counts) noexcept;
[[nodiscard]] std::uint64_t sim_rings_offset(const SimCounts& counts) noexcept;

// Checks a header read from a file of `file_size` bytes: magic, layout
// version, counts within bounds, `size` equal to `sim_size` of the counts and
// to `file_size`, `reserved` 0. INVALID_ARGUMENT naming the first field that
// is wrong. Does not check the owner, which needs the file's `fstat`.
[[nodiscard]] Status check_sim_header(const SimHeader& header,
                                      std::uint64_t file_size) noexcept;

// True if `text` holds 1 to 31 bytes from '!' to '~', then only NULs.
[[nodiscard]] bool valid_sim_text(const SimText& text) noexcept;

}  // namespace scada::io::sim

#endif  // SCADA_IO_SIM_STATE_H
