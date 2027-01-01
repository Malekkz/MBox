#ifndef SCADA_IO_SIM_COMMAND_H
#define SCADA_IO_SIM_COMMAND_H

// The commands of the simulator's control tool `scada-io-sim` (driver
// interface contract 14, "the control tool"; #107, D-307). One command per
// line of text, words separated by single or repeated spaces:
//
//   set CHANNEL LINE VALUE           an input's value, over its profile
//   clear CHANNEL LINE               back to the profile
//   open CHANNEL ok|failed|absent|refused
//                                    how the channel's next opens answer
//   calls CHANNEL ok|failed          every call FAILED (silence), or not
//   delay CHANNEL read|write|safe MS a call takes at least MS ms
//   writes CHANNEL LINE apply|refuse a write of the line applied or REFUSED
//   report CHANNEL                   the channel's writes, in order
//   levels CHANNEL                   each line's level, or unset
//
// CHANNEL is a channel's name and LINE a line's key in the state (its
// `line` or `channel` as the configuration writes it): 1 to 31 bytes of
// printable ASCII other than a space. VALUE is a finite decimal number;
// MS is 0 to 60,000.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace scada::io::sim {

// The longest name of a channel or a line key, in bytes (D-307).
inline constexpr std::size_t MAX_NAME_BYTES = 31;
// The longest delay a call can be given: 4 s, so that a simulator call's
// bound stays under the cap of driver interface 13.5 (D-359).
inline constexpr std::uint32_t MAX_DELAY_MS = 4'000;

// How a channel's opens answer (`open`).
enum class OpenFault : std::uint8_t { NONE = 0, FAILED, ABSENT, REFUSED };

// Which call a `delay` applies to.
enum class Call : std::uint8_t { READ = 0, WRITE, SAFE };

// How a write of a line is answered (`writes`).
enum class WriteMode : std::uint8_t { APPLY = 0, REFUSE };

struct SetInput {
    std::string channel;
    std::string line;
    double value = 0;
};

struct ClearInput {
    std::string channel;
    std::string line;
};

struct SetOpen {
    std::string channel;
    OpenFault fault = OpenFault::NONE;
};

struct SetCalls {
    std::string channel;
    bool failed = false;
};

struct SetDelay {
    std::string channel;
    Call call = Call::READ;
    std::uint32_t ms = 0;
};

struct SetWrites {
    std::string channel;
    std::string line;
    WriteMode mode = WriteMode::APPLY;
};

// `report` (`levels` false) or `levels` (`levels` true).
struct Read {
    std::string channel;
    bool levels = false;
};

// A line that is not a command: why.
struct CommandError {
    std::string message;
};

using Command = std::variant<SetInput, ClearInput, SetOpen, SetCalls, SetDelay,
                             SetWrites, Read, CommandError>;

// The longest line a command may be, in bytes.
inline constexpr std::size_t MAX_COMMAND_BYTES = 1024;

// Parses one line, without its line end. Anything else than the forms above
// is a CommandError naming what is wrong. Allocates; for the control tool,
// never for a process under test.
[[nodiscard]] Command parse_command(std::string_view line);

}  // namespace scada::io::sim

#endif  // SCADA_IO_SIM_COMMAND_H
