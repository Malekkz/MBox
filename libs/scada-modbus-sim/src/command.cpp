#include "scada/modbus_sim/command.h"

#include "scada/modbus_sim/device.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::modbus_sim {

namespace {

constexpr std::size_t MAX_LINE_BYTES = 4096;
constexpr std::size_t MAX_WORDS = 256;
constexpr int HEX = 16;
constexpr int DECIMAL = 10;
// The words of the commands that take a fixed number of them.
constexpr std::size_t WORDS_OF_GAP = 5;
// `writes L U TABLE ADDRESS`.
constexpr std::size_t WORDS_OF_WRITES = 5;
constexpr std::size_t WORDS_OF_SENTINEL = 6;
constexpr std::size_t WORDS_OF_RAMP = 7;
constexpr std::size_t WORDS_OF_RANGE = 7;
constexpr std::size_t FIRST_VALUE = 5;
constexpr std::uint32_t MAX_UNIT = 255;
constexpr std::uint32_t MAX_VALUE = 0xFFFF;
constexpr std::uint32_t MAX_CODE = 0xFF;
// `noise` and `split`: at most a whole RTU frame of bytes, a minute apart.
constexpr std::uint32_t MAX_RTU_BYTES = 256;
constexpr std::uint32_t MAX_PIECE_GAP_MS = 60'000;

struct Word {
    std::string_view name;
    std::uint8_t value;
};

constexpr std::array<Word, 4> TABLES{{
    {"coil", static_cast<std::uint8_t>(Table::COIL)},
    {"discrete", static_cast<std::uint8_t>(Table::DISCRETE)},
    {"input", static_cast<std::uint8_t>(Table::INPUT)},
    {"holding", static_cast<std::uint8_t>(Table::HOLDING)},
}};

constexpr std::array<Word, 3> RANGES{{
    {"atomic", static_cast<std::uint8_t>(Range::Kind::ATOMIC)},
    {"side_effect", static_cast<std::uint8_t>(Range::Kind::SIDE_EFFECT)},
    {"write_only", static_cast<std::uint8_t>(Range::Kind::WRITE_ONLY)},
}};

// The faults, each with whether it takes a value.
struct FaultWord {
    std::string_view name;
    Fault::Kind kind;
    bool valued;
};

constexpr std::array<FaultWord, 18> FAULTS{{
    {"delay", Fault::Kind::DELAY, true},
    {"silent", Fault::Kind::SILENT, false},
    {"exception", Fault::Kind::EXCEPTION, true},
    {"broken", Fault::Kind::BROKEN, false},
    {"short", Fault::Kind::SHORT, false},
    {"other_tid", Fault::Kind::OTHER_TID, false},
    {"other_unit", Fault::Kind::OTHER_UNIT, false},
    {"oversize", Fault::Kind::OVERSIZE, false},
    {"close", Fault::Kind::CLOSE, false},
    {"max_quantity", Fault::Kind::MAX_QUANTITY, true},
    {"min_interval", Fault::Kind::MIN_INTERVAL, true},
    {"ignore", Fault::Kind::IGNORE, false},
    {"clamp", Fault::Kind::CLAMP, true},  // LOW HIGH
    {"apply_late", Fault::Kind::APPLY_LATE, true},
    {"echo_address", Fault::Kind::ECHO_ADDRESS, false},
    {"echo_value", Fault::Kind::ECHO_VALUE, false},
    {"noise", Fault::Kind::NOISE, true},
    {"split", Fault::Kind::SPLIT, true},  // BYTES MS
}};

struct ListenerWord {
    std::string_view name;
    ListenerCommand::Kind kind;
    bool valued;
};

constexpr std::array<ListenerWord, 8> LISTENER_WORDS{{
    {"refuse", ListenerCommand::Kind::REFUSE, false},
    {"accept", ListenerCommand::Kind::ACCEPT, false},
    {"silent", ListenerCommand::Kind::SILENT, false},
    {"answer", ListenerCommand::Kind::ANSWER, false},
    {"close", ListenerCommand::Kind::CLOSE, false},
    {"stop_reading", ListenerCommand::Kind::STOP_READING, true},
    {"idle_close", ListenerCommand::Kind::IDLE_CLOSE, true},
    {"max_connections", ListenerCommand::Kind::MAX_CONNECTIONS, true},
}};

// The words of a line, at most MAX_WORDS of them.
std::optional<std::vector<std::string_view>> split(std::string_view line) {
    std::vector<std::string_view> words;
    std::size_t start = 0;
    while (start < line.size()) {
        while (start < line.size() && line[start] == ' ') {
            ++start;
        }
        const std::size_t end = line.find(' ', start);
        const std::size_t stop =
            end == std::string_view::npos ? line.size() : end;
        if (stop > start) {
            if (words.size() == MAX_WORDS) {
                return std::nullopt;
            }
            words.push_back(line.substr(start, stop - start));
        }
        start = stop;
    }
    return words;
}

// A number of at most `most`, decimal or `0x` hex.
std::optional<std::uint32_t> number(std::string_view text, std::uint32_t most) {
    int base = DECIMAL;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = HEX;
    }
    std::uint32_t value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || error != std::errc{} ||
        end != text.data() + text.size() || value > most) {
        return std::nullopt;
    }
    return value;
}

template <std::size_t N>
std::optional<std::uint8_t> word(std::string_view text,
                                 const std::array<Word, N>& words) {
    for (const Word& each : words) {
        if (each.name == text) {
            return each.value;
        }
    }
    return std::nullopt;
}

class Parser {
public:
    explicit Parser(std::vector<std::string_view> words)
        : words_(std::move(words)) {}

    Command parse() {
        if (words_.empty()) {
            return error("an empty command");
        }
        if (words_[0] == "listener") {
            return listener();
        }
        return device();
    }

private:
    static Command error(std::string message) {
        return CommandError{.message = std::move(message)};
    }

    [[nodiscard]] bool has(std::size_t index) const noexcept {
        return index < words_.size();
    }

    Command listener() {
        if (!has(2)) {
            return error("listener needs a name and an action");
        }
        ListenerCommand command;
        command.listener = std::string(words_[1]);
        for (const ListenerWord& each : LISTENER_WORDS) {
            if (each.name != words_[2]) {
                continue;
            }
            command.kind = each.kind;
            const std::size_t expected = each.valued ? 4 : 3;
            if (words_.size() != expected) {
                return error(
                    "listener " + std::string(words_[2]) +
                    (each.valued ? " takes one number" : " takes nothing"));
            }
            if (each.valued) {
                const std::optional<std::uint32_t> value = number(
                    words_[3], std::numeric_limits<std::uint32_t>::max());
                if (!value) {
                    return error("not a number: " + std::string(words_[3]));
                }
                command.number = *value;
            }
            return command;
        }
        return error("no listener action " + std::string(words_[2]));
    }

    Command device() {
        if (!has(2)) {
            return error("a command needs a listener and a unit");
        }
        DeviceCommand command;
        command.listener = std::string(words_[1]);
        const std::optional<std::uint32_t> unit = number(words_[2], MAX_UNIT);
        if (!unit) {
            return error("not a unit id: " + std::string(words_[2]));
        }
        command.unit = static_cast<std::uint8_t>(*unit);
        const std::string_view verb = words_[0];
        if (verb == "device") {
            return create(command);
        }
        if (verb == "set") {
            return set(command);
        }
        if (verb == "ramp") {
            return ramp(command);
        }
        if (verb == "range") {
            return range(command);
        }
        if (verb == "fault") {
            return fault(command);
        }
        if (verb == "clear" && words_.size() == 3) {
            command.kind = DeviceCommand::Kind::CLEAR;
            return command;
        }
        if (verb == "writes" && words_.size() == WORDS_OF_WRITES) {
            command.kind = DeviceCommand::Kind::WRITES;
            std::string why;
            if (!place(command, 3, why)) {
                return error(why);
            }
            return command;
        }
        if (verb == "restart" && words_.size() == 4) {
            command.kind = DeviceCommand::Kind::RESTART;
            const std::optional<std::uint32_t> silent_ms =
                number(words_[3], std::numeric_limits<std::uint32_t>::max());
            if (!silent_ms) {
                return error("not a number: " + std::string(words_[3]));
            }
            command.number = *silent_ms;
            return command;
        }
        return error("no command " + std::string(verb) + " of " +
                     std::to_string(words_.size()) + " words");
    }

    Command create(DeviceCommand command) {
        command.kind = DeviceCommand::Kind::CREATE;
        if (words_.size() == 3) {
            return command;
        }
        if (words_.size() < WORDS_OF_GAP || words_[3] != "gap") {
            return error("device takes `gap illegal|zero|sentinel V`");
        }
        if (words_[4] == "illegal" && words_.size() == WORDS_OF_GAP) {
            command.gap = Gap::ILLEGAL;
        } else if (words_[4] == "zero" && words_.size() == WORDS_OF_GAP) {
            command.gap = Gap::ZERO;
        } else if (words_[4] == "sentinel" &&
                   words_.size() == WORDS_OF_SENTINEL) {
            const std::optional<std::uint32_t> value =
                number(words_[WORDS_OF_SENTINEL - 1], MAX_VALUE);
            if (!value) {
                return error("not a register value: " +
                             std::string(words_[WORDS_OF_SENTINEL - 1]));
            }
            command.gap = Gap::SENTINEL;
            command.sentinel = static_cast<std::uint16_t>(*value);
        } else {
            return error("device takes `gap illegal|zero|sentinel V`");
        }
        return command;
    }

    // TABLE ADDRESS at `index` and the next word.
    bool place(DeviceCommand& command, std::size_t index, std::string& why) {
        if (!has(index + 1)) {
            why = "a table and an address are missing";
            return false;
        }
        const std::optional<std::uint8_t> table = word(words_[index], TABLES);
        const std::optional<std::uint32_t> address =
            number(words_[index + 1], MAX_VALUE);
        if (!table || !address) {
            why = "not a table and an address: " + std::string(words_[index]) +
                  " " + std::string(words_[index + 1]);
            return false;
        }
        command.table = static_cast<Table>(*table);
        command.address = static_cast<std::uint16_t>(*address);
        return true;
    }

    Command set(DeviceCommand command) {
        command.kind = DeviceCommand::Kind::SET;
        std::string why;
        if (!place(command, 3, why)) {
            return error(why);
        }
        if (!has(FIRST_VALUE)) {
            return error("set needs at least one value");
        }
        for (std::size_t index = FIRST_VALUE; index < words_.size(); ++index) {
            const std::optional<std::uint32_t> value =
                number(words_[index], MAX_VALUE);
            if (!value) {
                return error("not a register value: " +
                             std::string(words_[index]));
            }
            command.values.push_back(static_cast<std::uint16_t>(*value));
        }
        if (std::uint32_t{command.address} + command.values.size() >
            MAX_VALUE + 1) {
            return error("set runs past the table");
        }
        return command;
    }

    Command ramp(DeviceCommand command) {
        command.kind = DeviceCommand::Kind::RAMP;
        std::string why;
        if (words_.size() != WORDS_OF_RAMP || !place(command, 3, why)) {
            return error(why.empty() ? "ramp takes TABLE ADDRESS STEP PERIOD_MS"
                                     : why);
        }
        const std::optional<std::uint32_t> step =
            number(words_[FIRST_VALUE], MAX_VALUE);
        const std::optional<std::uint32_t> period = number(
            words_[FIRST_VALUE + 1], std::numeric_limits<std::uint32_t>::max());
        if (!step || !period || *period == 0) {
            return error("ramp takes a step and a period above 0");
        }
        command.values.push_back(static_cast<std::uint16_t>(*step));
        command.number = *period;
        return command;
    }

    Command range(DeviceCommand command) {
        command.kind = DeviceCommand::Kind::RANGE;
        if (words_.size() != WORDS_OF_RANGE) {
            return error("range takes KIND TABLE FIRST LAST");
        }
        const std::optional<std::uint8_t> kind = word(words_[3], RANGES);
        const std::optional<std::uint8_t> table = word(words_[4], TABLES);
        const std::optional<std::uint32_t> first =
            number(words_[FIRST_VALUE], MAX_VALUE);
        const std::optional<std::uint32_t> last =
            number(words_[FIRST_VALUE + 1], MAX_VALUE);
        if (!kind || !table || !first || !last || *last < *first) {
            return error("range takes KIND TABLE FIRST LAST, FIRST <= LAST");
        }
        command.range = Range{.kind = static_cast<Range::Kind>(*kind),
                              .table = static_cast<Table>(*table),
                              .first = static_cast<std::uint16_t>(*first),
                              .last = static_cast<std::uint16_t>(*last)};
        return command;
    }

    Command fault(DeviceCommand command) {
        command.kind = DeviceCommand::Kind::FAULT;
        if (!has(3)) {
            return error("fault needs a kind");
        }
        const FaultWord* kind = nullptr;
        for (const FaultWord& each : FAULTS) {
            if (each.name == words_[3]) {
                kind = &each;
            }
        }
        if (kind == nullptr) {
            return error("no fault " + std::string(words_[3]));
        }
        command.fault.kind = kind->kind;
        std::size_t index = 4;
        if (const std::optional<std::string> why =
                leading_number(command.fault, index)) {
            return error(*why);
        }
        if (kind->valued) {
            const std::uint32_t most =
                kind->kind == Fault::Kind::EXCEPTION
                    ? MAX_CODE
                    : std::numeric_limits<std::uint32_t>::max();
            const std::optional<std::uint32_t> value =
                has(index) ? number(words_[index], most) : std::nullopt;
            if (!value) {
                return error("fault " + std::string(kind->name) +
                             " takes a number");
            }
            command.fault.value = *value;
            ++index;
        }
        // noise BYTES VALUE: the byte written, when a number follows.
        if (kind->kind == Fault::Kind::NOISE && has(index)) {
            if (const std::optional<std::uint32_t> byte =
                    number(words_[index], MAX_CODE)) {
                command.fault.noise_byte = static_cast<std::uint8_t>(*byte);
                ++index;
            }
        }
        if (const std::optional<std::string> why =
                out_of_range(command.fault)) {
            return error(*why);
        }
        return fault_options(command, index);
    }

    // The number before a fault's value: clamp's LOW, split's BYTES, read
    // into `fault` at `index`, which moves past it. Why not, when it is
    // missing or out of range.
    std::optional<std::string> leading_number(Fault& fault,
                                              std::size_t& index) const {
        if (fault.kind == Fault::Kind::CLAMP) {
            // clamp LOW HIGH: the value kept within LOW to HIGH.
            const std::optional<std::uint32_t> low =
                has(index) ? number(words_[index], MAX_VALUE) : std::nullopt;
            if (!low) {
                return "clamp takes LOW HIGH";
            }
            fault.low = *low;
            ++index;
        } else if (fault.kind == Fault::Kind::SPLIT) {
            // split BYTES MS: the answer written BYTES at a time, MS apart.
            const std::optional<std::uint32_t> piece =
                has(index) ? number(words_[index], MAX_RTU_BYTES)
                           : std::nullopt;
            if (!piece || *piece == 0) {
                return "split takes BYTES MS, BYTES 1 to 256";
            }
            fault.piece = *piece;
            ++index;
        }
        return std::nullopt;
    }

    // Why `fault`'s value is out of its kind's range; nothing when it is
    // not.
    static std::optional<std::string> out_of_range(const Fault& fault) {
        if (fault.kind == Fault::Kind::NOISE && fault.value > MAX_RTU_BYTES) {
            return "noise takes BYTES up to 256";
        }
        if (fault.kind == Fault::Kind::SPLIT &&
            fault.value > MAX_PIECE_GAP_MS) {
            return "split takes MS up to 60000";
        }
        if (fault.kind == Fault::Kind::CLAMP &&
            (fault.value > MAX_VALUE || fault.value < fault.low)) {
            return "clamp takes LOW HIGH, LOW <= HIGH <= 65535";
        }
        return std::nullopt;
    }

    // The options that take one count: `after N`, `times N`, `late MS`.
    static bool is_counted_option(std::string_view option) {
        return option == "after" || option == "times" || option == "late";
    }

    // Sets counted option `option` of `fault` from `text`, or says why it
    // cannot: `times` takes a number above 0, and `late` is for an
    // exception only.
    static std::optional<std::string> counted_option(std::string_view option,
                                                     std::string_view text,
                                                     Fault& fault) {
        const std::optional<std::uint32_t> count =
            number(text, std::numeric_limits<std::uint32_t>::max());
        if (option == "after") {
            if (!count) {
                return "after takes a number";
            }
            fault.after = *count;
        } else if (option == "times") {
            if (!count || *count == 0) {
                return "times takes a number above 0";
            }
            fault.times = count;
        } else {
            if (fault.kind != Fault::Kind::EXCEPTION) {
                return "late is for an exception fault only";
            }
            if (!count) {
                return "late takes a number of ms";
            }
            fault.late_ms = *count;
        }
        return std::nullopt;
    }

    // `function F`, `addresses FIRST LAST`, and the counted options.
    Command fault_options(DeviceCommand command, std::size_t index) {
        while (index < words_.size()) {
            const std::string_view option = words_[index];
            if (option == "function" && has(index + 1)) {
                const std::optional<std::uint32_t> function =
                    number(words_[index + 1], MAX_CODE);
                if (!function) {
                    return error("not a function: " +
                                 std::string(words_[index + 1]));
                }
                command.fault.function = static_cast<std::uint8_t>(*function);
                index += 2;
            } else if (option == "addresses" && has(index + 2)) {
                const std::optional<std::uint32_t> first =
                    number(words_[index + 1], MAX_VALUE);
                const std::optional<std::uint32_t> last =
                    number(words_[index + 2], MAX_VALUE);
                if (!first || !last || *last < *first) {
                    return error("addresses takes FIRST LAST, FIRST <= LAST");
                }
                command.fault.addresses =
                    std::pair{static_cast<std::uint16_t>(*first),
                              static_cast<std::uint16_t>(*last)};
                index += 3;
            } else if (is_counted_option(option) && has(index + 1)) {
                if (const std::optional<std::string> why = counted_option(
                        option, words_[index + 1], command.fault)) {
                    return error(*why);
                }
                index += 2;
            } else {
                return error("no fault option " + std::string(option));
            }
        }
        return command;
    }

    std::vector<std::string_view> words_;
};

}  // namespace

Command parse_command(std::string_view line) {
    if (line.size() > MAX_LINE_BYTES) {
        return CommandError{.message = "a line longer than 4096 bytes"};
    }
    std::optional<std::vector<std::string_view>> words = split(line);
    if (!words) {
        return CommandError{.message = "a line of more than 256 words"};
    }
    return Parser(std::move(*words)).parse();
}

}  // namespace scada::modbus_sim
