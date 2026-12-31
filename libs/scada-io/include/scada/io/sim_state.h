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

#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/io/sim_command.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
inline constexpr std::uint32_t SIM_OPEN_REFUSED = 3;  // #675

// Values of `SimLine::write_mode`.
inline constexpr std::uint32_t SIM_WRITE_APPLY = 0;
inline constexpr std::uint32_t SIM_WRITE_REFUSE = 1;

// Values of `SimReport::call` and indexes of `SimChannel::delay_ms`.
inline constexpr std::uint32_t SIM_CALL_READ = 0;
inline constexpr std::uint32_t SIM_CALL_WRITE = 1;
inline constexpr std::uint32_t SIM_CALL_SAFE = 2;
inline constexpr std::uint32_t SIM_CALLS = 3;

// Values of `SimReport::result`: every attempt is reported, a refused one
// too (it stores no level).
inline constexpr std::uint16_t SIM_RESULT_APPLIED = 1;
inline constexpr std::uint16_t SIM_RESULT_REFUSED = 2;

// Values of `SimReport::writer`: the process that made the attempt, from
// the id its backend was given (`SimWriter`).
inline constexpr std::uint16_t SIM_WRITER_IO = 1;
inline constexpr std::uint16_t SIM_WRITER_SAFE = 2;

// Who writes: `scada-io`, or its stop step `scada-io-safe` (DI 13.4).
enum class SimWriter : std::uint8_t { IO = 1, SAFE };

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

// One write attempt in a channel's ring. `seq` is stored with release after
// the other fields, and the channel's `written` after it, so a reader that
// takes only slots below `written` sees each whole: a slot is never
// published part way. `seq` is the attempt's number in the ring plus one (0
// is a slot never written); the reader's check of it guards against a file
// changed by something other than a writer.
struct SimReport {
    std::int64_t time_ns;  // CLOCK_MONOTONIC
    std::uint32_t line;    // index within the channel
    std::uint32_t call;    // SIM_CALL_WRITE or SIM_CALL_SAFE
    std::uint32_t value;   // 0 or 1, the value asked for
    std::uint16_t result;  // SIM_RESULT_*
    std::uint16_t writer;  // SIM_WRITER_*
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

// One channel of a state to create: its configured name and its lines'
// keys (a `line`'s offset or name, or an analog `channel`), each 1 to 31
// printable bytes, distinct within the channel.
struct SimChannelSpec {
    std::string name;
    std::vector<std::string> lines;
};

// A line's level in the report: empty if no write reached it since the
// state was created.
struct SimLevel {
    std::string key;
    std::optional<bool> level;
};

// One write attempt in the report. `complete` is false for a slot that
// does not read as one the writer published (its sequence number is not the
// one expected, or a field is outside its values): the file was changed by
// something other than a writer, and the other fields are not to be
// trusted. A writer never publishes a slot part way.
struct SimWrite {
    bool complete = false;
    std::uint32_t line = 0;  // index within the channel
    Call call = Call::WRITE;
    bool value = false;    // the value asked for
    bool applied = false;  // false: refused, no level was stored
    SimWriter writer = SimWriter::IO;
    std::int64_t time_ns = 0;
};

// A channel's report: its writes in order, and how many the full ring
// dropped.
struct SimReportCopy {
    std::vector<SimWrite> writes;
    std::uint64_t dropped = 0;
};

// The state, mapped. Move-only; owns the descriptor (which carries the
// lock) and the mapping.
//
// Every index read from the mapping is checked against the header's counts
// at each use, since another process may write it (DI 14).
class SimState {
public:
    SimState() noexcept = default;

    // The tool. Creates the file at `path` with mode 0660, failing with
    // ALREADY_EXISTS if anything is there (it never follows a link), and
    // writes the layout for `channels` with `ring_slots` writes per ring,
    // every line unset; the header's magic last. INVALID_ARGUMENT for a
    // spec out of bounds (a name or key not 1 to 31 printable bytes, a
    // repeated name or key, counts outside SIM_MAX_*); IO_ERROR, errno set,
    // if the file cannot be made. The state is then mapped read-write.
    [[nodiscard]] static Result<SimState> create(
        const std::string& path, std::span<const SimChannelSpec> channels,
        std::uint32_t ring_slots);

    // `scada-io`, `scada-io-safe` and the tool. Opens the file at `path`
    // without following a link and checks, in this order: a regular file,
    // not writable by others, its size and header (`check_sim_header`), its
    // owner the uid the header records, and every channel's name, line
    // range and every line's key. NOT_FOUND if there is no file, IO_ERROR,
    // errno set, if it cannot be opened or mapped, DATA_CORRUPT naming the
    // first check that fails.
    [[nodiscard]] static Result<SimState> open(const std::string& path,
                                               MapAccess access) noexcept;

    // True if a state is mapped.
    [[nodiscard]] bool valid() const noexcept { return region_.valid(); }

    // The channel's index, or empty if no channel has the name.
    [[nodiscard]] std::optional<std::uint32_t> find_channel(
        std::string_view name) const noexcept;

    // The line's index within `channel`, or empty if the channel has no
    // line of that key (or the channel's range is no longer valid).
    [[nodiscard]] std::optional<std::uint32_t> find_line(
        std::uint32_t channel, std::string_view key) const noexcept;

    // The number of lines of `channel`; 0 for an index out of range.
    [[nodiscard]] std::uint32_t line_count(
        std::uint32_t channel) const noexcept;

    // The tool's settings (a read-write mapping). Indexes out of range are
    // ignored: the tool found them with `find_channel` and `find_line`.
    void set_input(std::uint32_t channel, std::uint32_t line,
                   std::optional<double> value) noexcept;
    void set_open_fault(std::uint32_t channel, OpenFault fault) noexcept;
    void set_calls_failed(std::uint32_t channel, bool failed) noexcept;
    void set_delay(std::uint32_t channel, Call call,
                   std::uint32_t millis) noexcept;
    void set_write_mode(std::uint32_t channel, std::uint32_t line,
                        WriteMode mode) noexcept;

    // The settings as the backend reads them, from any thread. A value
    // outside its enumeration reads as the fault (FAILED, REFUSE); an index
    // out of range as NONE, not failed, no delay and no input.
    SCADA_RT [[nodiscard]] OpenFault open_fault(
        std::uint32_t channel) const noexcept;
    SCADA_RT [[nodiscard]] bool calls_failed(
        std::uint32_t channel) const noexcept;
    SCADA_RT [[nodiscard]] std::uint32_t delay_ms(std::uint32_t channel,
                                                  Call call) const noexcept;
    SCADA_RT [[nodiscard]] std::optional<double> input(
        std::uint32_t channel, std::uint32_t line) const noexcept;

    // A write attempt of `call` (WRITE or SAFE) by `writer`, from the one
    // thread that serves the channel (DI 14). If the line's writes are
    // refused, `refused` is set and no level is stored; otherwise the level
    // is stored. Either way the attempt, with its result and writer, is
    // appended to the channel's ring, or counted as dropped if it is full.
    // False for an index out of range or a read-only mapping. No system
    // call.
    SCADA_RT [[nodiscard]] bool write(std::uint32_t channel, std::uint32_t line,
                                      Call call, bool value,
                                      std::int64_t time_ns, SimWriter writer,
                                      bool& refused) const noexcept;

    // True if the tool set the line's writes to be refused; false for an
    // index out of range.
    SCADA_RT [[nodiscard]] bool refuses(std::uint32_t channel,
                                        std::uint32_t line) const noexcept;

    // The report, for the tool and tests. Allocates.
    [[nodiscard]] std::vector<SimLevel> levels(std::uint32_t channel) const;
    [[nodiscard]] SimReportCopy report(std::uint32_t channel) const;

    // `scada-io`: takes the file's open file description lock (F_OFD_SETLK,
    // write) without waiting, and holds it until this state is destroyed.
    // UNAVAILABLE if another holds it; IO_ERROR, errno set, otherwise.
    [[nodiscard]] Status lock() const noexcept;

private:
    SimState(Fd file, MappedRegion region, const SimCounts& counts) noexcept
        : file_(std::move(file)), region_(std::move(region)), counts_(counts) {}

    // The channel or line slot, or null for an index out of range; a line's
    // range is read from its channel and checked at each use.
    [[nodiscard]] SimChannel* channel_slot(
        std::uint32_t channel) const noexcept;
    [[nodiscard]] SimLine* line_slot(std::uint32_t channel,
                                     std::uint32_t line) const noexcept;

    Fd file_;
    MappedRegion region_;
    SimCounts counts_;
};

}  // namespace scada::io::sim

#endif  // SCADA_IO_SIM_STATE_H
