#ifndef SCADA_MODBUS_SIM_DEVICE_H
#define SCADA_MODBUS_SIM_DEVICE_H

// One simulated Modbus device (driver interface contract 14, items 1, 2, 4,
// 6, 7, 10; decision D-243): its four tables, what it answers for an
// address it does not map, its ranges, and the faults the test sets on it.
// A device belongs to one unit id of one listener. Not thread-safe: the
// simulator's one thread owns every device.

#include "scada/modbus_sim/frame.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace scada::modbus_sim {

// The four tables.
enum class Table : std::uint8_t { COIL = 0, DISCRETE, INPUT, HOLDING };

// The table function 1 to 4 reads: 1 coils, 2 discrete inputs, 3 holding
// registers, 4 input registers.
[[nodiscard]] constexpr Table table_of(std::uint8_t function) noexcept {
    switch (function) {
        case 1:
            return Table::COIL;
        case 2:
            return Table::DISCRETE;
        case 4:
            return Table::INPUT;
        default:
            return Table::HOLDING;
    }
}

// What the device answers for an address it does not map (DI 14, item 6).
enum class Gap : std::uint8_t { ILLEGAL, ZERO, SENTINEL };

// A range of the device's addresses (DI 14, items 6 and 7).
struct Range {
    enum class Kind : std::uint8_t {
        ATOMIC,       // a read that covers part of it is refused (03)
        SIDE_EFFECT,  // read once per client, then 0 for that client
        WRITE_ONLY,   // never read: illegal address (02)
    };
    Kind kind = Kind::ATOMIC;
    Table table = Table::HOLDING;
    std::uint16_t first = 0;
    std::uint16_t last = 0;
};

// A fault the test sets (DI 14, items 2 and 4). Faults apply in the order
// set; the first that matches a request decides, and counts one of its
// `times` (none: every request).
struct Fault {
    enum class Kind : std::uint8_t {
        DELAY,         // answer `value` ms late
        SILENT,        // read the request, answer nothing
        EXCEPTION,     // answer exception `value`
        BROKEN,        // answer a frame the driver must refuse: TCP, a bad
                       // protocol id; RTU, both CRC bytes inverted
        SHORT,         // a read's answer one data byte short, its byte
                       // count and length agreeing with what is sent
        OTHER_TID,     // answer with the transaction id plus one
        OTHER_UNIT,    // answer as unit id plus one
        OVERSIZE,      // answer 300 bytes: TCP, claiming a 254-byte
                       // length; RTU, the unit id, the function and a byte
                       // count of 255
        CLOSE,         // close the connection, no answer
        MAX_QUANTITY,  // a read of more than `value` units: exception 03
        MIN_INTERVAL,  // a request within `value` ms of the last: busy (06)
        // Writes (DI 14, item 8):
        IGNORE,      // a write answered as done, nothing applied
        CLAMP,       // each value written kept within `low` to `value`
        APPLY_LATE,  // a write answered at once, applied `value` ms later
        // A write applied, and its echo's address (ECHO_ADDRESS) or its
        // value or quantity (ECHO_VALUE) plus one (D-285).
        ECHO_ADDRESS,
        ECHO_VALUE,
        // Delivery (D-288), any framing; the answer itself is the normal
        // one:
        NOISE,  // `value` bytes of `noise_byte` written just before the
                // answer
        SPLIT,  // the answer written `piece` bytes at a time, `value` ms
                // apart
    };
    Kind kind = Kind::SILENT;
    std::uint32_t value = 0;
    std::uint32_t low = 0;    // CLAMP: the least value kept
    std::uint32_t piece = 0;  // SPLIT: the bytes of each write
    // NOISE: the byte written, 0x00 unless the command gives one (#106,
    // r-3b): a unit id's, so that the line reads "requested unit, wrong
    // function".
    std::uint8_t noise_byte = 0;
    // Only for this function (0: any) and these addresses (a request that
    // reads any of them).
    std::uint8_t function = 0;
    std::optional<std::pair<std::uint16_t, std::uint16_t>> addresses;
    std::optional<std::uint32_t> times;
    // The first `after` requests that match pass untouched: a list whose
    // first steps are applied and the rest not (DI 14, item 8).
    std::uint32_t after = 0;
    // EXCEPTION: the answer held this many ms, as a gateway answers 0x0B
    // for a unit that is gone only after its own time-out (#108, ruling
    // Q1).
    std::uint32_t late_ms = 0;
};

// What the device does with one request.
struct Reply {
    enum class Kind : std::uint8_t {
        ANSWER,  // write `frame`, after `delay_ms`
        SILENT,  // write nothing
        CLOSE,   // close the connection
    };
    // A frame wrong on purpose, which each framing makes its own way.
    enum class Mark : std::uint8_t { NONE, BROKEN, OVERSIZE };
    Kind kind = Kind::ANSWER;
    std::uint32_t delay_ms = 0;
    std::vector<std::byte> frame;  // in Modbus TCP framing
    Mark mark = Mark::NONE;
    std::uint32_t noise = 0;  // bytes of `noise_byte` before it
    std::uint8_t noise_byte = 0;
    std::uint32_t piece = 0;         // bytes per write; 0: all at once
    std::uint32_t piece_gap_ms = 0;  // between two pieces
};

// The bytes `reply` puts on the wire of `framing`, noise first: the TCP
// frame as it is, or its RTU frame (to_rtu), the CRC inverted for a BROKEN
// mark; an OVERSIZE mark on RTU is 300 bytes, `request`'s unit id and
// function, a byte count of 255 and zeros.
[[nodiscard]] std::vector<std::byte> wire_bytes(const Reply& reply,
                                                const Request& request,
                                                Framing framing);

class Device {
public:
    Device() = default;

    void set_gap(Gap gap, std::uint16_t sentinel) noexcept {
        gap_ = gap;
        sentinel_ = sentinel;
    }

    // Sets `values` from `address` on; a bit table takes 0 or anything else
    // as 1. A value set ends every client's clear of a side-effect address.
    void set(Table table, std::uint16_t address,
             std::span<const std::uint16_t> values);

    // A register that counts `step` per `period_ms` of the clock from the
    // simulator's start, wrapping at 65,536 (DI 14, item 1: values that
    // follow a pattern). A set of the address ends it.
    void ramp(Table table, std::uint16_t address, std::uint16_t step,
              std::uint32_t period_ms);

    void add_range(const Range& range) { ranges_.push_back(range); }
    void add_fault(const Fault& fault) { faults_.push_back(fault); }
    void clear_faults() noexcept { faults_.clear(); }

    // Silent for `silent_ms` from `now_ms`, as after a power-up (DI 14, items 2
    // and 10), with every value set before back to the first values set.
    void restart(std::int64_t now_ms, std::uint32_t silent_ms);

    // The reply to a read `request` from `client` at `now_ms` (the
    // simulator's clock, in ms from its start).
    [[nodiscard]] Reply reply(const Request& request, std::uint64_t client,
                              std::int64_t now_ms);

    // The writes the device answered as done that covered `address` of
    // `table`, ignored ones included (DI 14, item 8).
    [[nodiscard]] std::uint32_t writes(Table table,
                                       std::uint16_t address) const;

    // The reply to a request of a function the simulator does not serve.
    [[nodiscard]] Reply unsupported(const Request& request,
                                    std::int64_t now_ms) const;

private:
    using Key = std::pair<Table, std::uint16_t>;

    struct Ramp {
        std::uint16_t step = 1;
        std::uint32_t period_ms = 1;
    };

    // The first fault that matches, counted; none when none does.
    std::optional<Fault> take_fault(const Request& request,
                                    std::int64_t now_ms);
    // The values of a read, or the exception code that refuses it.
    std::optional<std::uint8_t> read(const Request& request,
                                     std::uint64_t client, std::int64_t now_ms,
                                     std::vector<std::uint16_t>& values);
    [[nodiscard]] bool in_range(Range::Kind kind, Table table,
                                std::uint16_t address) const noexcept;
    [[nodiscard]] Reply answer(const Request& request, const Fault* fault,
                               std::uint64_t client, std::int64_t now_ms);
    // The answer to a write: applied as `fault` says, or refused.
    [[nodiscard]] Reply answer_write(const Request& request, const Fault* fault,
                                     std::int64_t now_ms);
    // Applies the late writes due by `now_ms`.
    void apply_due(std::int64_t now_ms);

    // A write applied later (Fault::Kind::APPLY_LATE).
    struct LateWrite {
        std::int64_t due_ms = 0;
        Table table = Table::HOLDING;
        std::uint16_t address = 0;
        std::vector<std::uint16_t> values;
    };

    std::map<Key, std::uint16_t> values_;
    std::map<Key, std::uint16_t> first_values_;
    std::map<Key, Ramp> ramps_;
    std::set<std::pair<std::uint64_t, Key>> cleared_;
    std::vector<Range> ranges_;
    std::vector<Fault> faults_;
    std::vector<LateWrite> late_;
    std::map<Key, std::uint32_t> writes_;
    Gap gap_ = Gap::ILLEGAL;
    std::uint16_t sentinel_ = 0;
    std::int64_t silent_until_ms_ = 0;
    std::optional<std::int64_t> last_request_ms_;
};

}  // namespace scada::modbus_sim

#endif  // SCADA_MODBUS_SIM_DEVICE_H
