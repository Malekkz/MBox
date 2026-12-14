#ifndef SCADA_MODBUS_SIM_COMMAND_H
#define SCADA_MODBUS_SIM_COMMAND_H

// The simulator's control commands (driver interface contract 14: "controlled
// by the test through a control socket"; decision D-243). One command per
// line of text, words separated by spaces; numbers decimal or `0x` hex. The
// same lines make up a map file (`--map`), read at start.
//
//   device L U [gap illegal|zero|sentinel V]
//   set L U TABLE ADDRESS VALUE...
//   ramp L U TABLE ADDRESS STEP PERIOD_MS
//   range L U atomic|side_effect|write_only TABLE FIRST LAST
//   fault L U KIND [VALUE] [function F] [addresses FIRST LAST] [times N]
//   clear L U
//   restart L U MS
//   listener L refuse|accept|silent|answer|close
//   listener L stop_reading MS
//   listener L idle_close MS
//   listener L max_connections N
//
// L is a listener named on the command line, U a unit id (0 to 255), TABLE
// one of coil, discrete, input, holding. KIND is one of delay MS, silent,
// exception CODE, broken, other_tid, other_unit, oversize, close,
// max_quantity N, min_interval MS, and for writes ignore, clamp LOW HIGH,
// apply_late MS, echo_address, echo_value; noise BYTES [VALUE] and split
// BYTES MS in any framing (device.h, Fault).

#include "scada/modbus_sim/device.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace scada::modbus_sim {

// A command that names a device: `device`, `set`, `ramp`, `range`,
// `fault`, `clear`, `restart`, and the query `writes`.
struct DeviceCommand {
    enum class Kind : std::uint8_t {
        CREATE,
        SET,
        RAMP,
        RANGE,
        FAULT,
        CLEAR,
        RESTART,
        WRITES,  // the count of writes of `table`'s `address`
    };
    Kind kind = Kind::CREATE;
    std::string listener;
    std::uint8_t unit = 0;
    Gap gap = Gap::ILLEGAL;
    std::uint16_t sentinel = 0;
    Table table = Table::HOLDING;
    std::uint16_t address = 0;
    std::vector<std::uint16_t> values;  // SET; RAMP: step
    std::uint32_t number = 0;           // RAMP: period; RESTART: ms
    Range range{};
    Fault fault{};
};

// A command that names a listener.
struct ListenerCommand {
    enum class Kind : std::uint8_t {
        REFUSE,           // close every connection as soon as it is taken
        ACCEPT,           // take connections again
        SILENT,           // read requests, answer none (any unit)
        ANSWER,           // answer again
        CLOSE,            // close every open connection now
        STOP_READING,     // read nothing for `number` ms (DI 14, item 3)
        IDLE_CLOSE,       // close a connection idle for `number` ms; 0: never
        MAX_CONNECTIONS,  // refuse a connection past `number` open ones
    };
    Kind kind = Kind::ACCEPT;
    std::string listener;
    std::uint32_t number = 0;
};

// A line that is not a command: why.
struct CommandError {
    std::string message;
};

using Command = std::variant<DeviceCommand, ListenerCommand, CommandError>;

// Parses one line (without its line end). A line of at most 4,096 bytes
// and 256 words; longer is an error. Allocates; for the control thread.
[[nodiscard]] Command parse_command(std::string_view line);

}  // namespace scada::modbus_sim

#endif  // SCADA_MODBUS_SIM_COMMAND_H
