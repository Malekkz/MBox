#include "scada/io/sim_command.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::io::sim {

namespace {

// The most words a command has (`delay CHANNEL CALL MS`).
constexpr std::size_t MAX_WORDS = 4;
// Printable ASCII other than a space.
constexpr char FIRST_PRINTABLE = '!';
constexpr char LAST_PRINTABLE = '~';

// Up to MAX_WORDS + 1 words of `line`: one more than any command takes,
// so that a line with too many is told apart.
struct Words {
    std::array<std::string_view, MAX_WORDS + 1> word{};
    std::size_t count = 0;
};

Words split(std::string_view line) {
    Words out;
    std::size_t pos = 0;
    while (pos < line.size() && out.count < out.word.size()) {
        if (line[pos] == ' ') {
            ++pos;
            continue;
        }
        const std::size_t end = line.find(' ', pos);
        const std::size_t stop =
            end == std::string_view::npos ? line.size() : end;
        out.word.at(out.count) = line.substr(pos, stop - pos);
        ++out.count;
        pos = stop;
    }
    return out;
}

bool is_name(std::string_view word) {
    if (word.empty() || word.size() > MAX_NAME_BYTES) {
        return false;
    }
    return std::ranges::all_of(word, [](char each) {
        return each >= FIRST_PRINTABLE && each <= LAST_PRINTABLE;
    });
}

std::optional<double> finite_number(std::string_view word) {
    double value = 0;
    const char* const end = word.data() + word.size();
    const std::from_chars_result read =
        std::from_chars(word.data(), end, value, std::chars_format::fixed);
    if (word.empty() || read.ec != std::errc{} || read.ptr != end ||
        !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::uint32_t> delay_ms(std::string_view word) {
    std::uint32_t value = 0;
    const char* const end = word.data() + word.size();
    const std::from_chars_result read =
        std::from_chars(word.data(), end, value);
    if (word.empty() || read.ec != std::errc{} || read.ptr != end ||
        value > MAX_DELAY_MS) {
        return std::nullopt;
    }
    return value;
}

// `word` with each byte outside '!' to '~' written as \xHH, so that an
// error message never carries a control character to a terminal or a log.
std::string printable(std::string_view word) {
    constexpr std::string_view HEX = "0123456789abcdef";
    constexpr unsigned NIBBLE_BITS = 4;
    constexpr unsigned NIBBLE = 0x0f;
    std::string out;
    for (const char each : word) {
        if (each >= FIRST_PRINTABLE && each <= LAST_PRINTABLE) {
            out += each;
            continue;
        }
        const auto byte = static_cast<unsigned char>(each);
        out += "\\x";
        out += HEX[byte >> NIBBLE_BITS];
        out += HEX[byte & NIBBLE];
    }
    return out;
}

CommandError error(std::string message) {
    return CommandError{.message = std::move(message)};
}

// The command `name` with `words` words; `words` counts the command's own.
Command with_words(const Words& words, std::size_t expected,
                   std::string_view name) {
    return error(std::string(name) + " takes " + std::to_string(expected - 1) +
                 " words, not " + std::to_string(words.count - 1));
}

std::string named(const Words& words, std::size_t index) {
    return std::string(words.word.at(index));
}

// `set C L V`, `clear C L` and `writes C L apply|refuse`.
Command parse_line_command(const Words& words, std::string_view verb) {
    const std::size_t count = verb == "clear" ? 3 : 4;
    if (words.count != count) {
        return with_words(words, count, verb);
    }
    if (!is_name(words.word.at(2))) {
        return error("the line is not a key of 1 to 31 printable bytes");
    }
    if (verb == "clear") {
        return ClearInput{.channel = named(words, 1), .line = named(words, 2)};
    }
    const std::string_view last = words.word.at(3);
    if (verb == "set") {
        const std::optional<double> value = finite_number(last);
        if (!value) {
            return error("the value is not a finite decimal number");
        }
        return SetInput{.channel = named(words, 1),
                        .line = named(words, 2),
                        .value = *value};
    }
    if (last != "apply" && last != "refuse") {
        return error("writes takes apply or refuse");
    }
    return SetWrites{
        .channel = named(words, 1),
        .line = named(words, 2),
        .mode = last == "apply" ? WriteMode::APPLY : WriteMode::REFUSE};
}

// `open C ok|failed|absent|refused` and `calls C ok|failed`.
Command parse_channel_mode(const Words& words, std::string_view verb) {
    if (words.count != 3) {
        return with_words(words, 3, verb);
    }
    const std::string_view how = words.word.at(2);
    if (verb == "calls") {
        if (how != "ok" && how != "failed") {
            return error("calls takes ok or failed");
        }
        return SetCalls{.channel = named(words, 1), .failed = how == "failed"};
    }
    if (how == "ok") {
        return SetOpen{.channel = named(words, 1), .fault = OpenFault::NONE};
    }
    if (how == "failed") {
        return SetOpen{.channel = named(words, 1), .fault = OpenFault::FAILED};
    }
    if (how == "absent") {
        return SetOpen{.channel = named(words, 1), .fault = OpenFault::ABSENT};
    }
    if (how == "refused") {
        return SetOpen{.channel = named(words, 1), .fault = OpenFault::REFUSED};
    }
    return error("open takes ok, failed, absent or refused");
}

// `delay C read|write|safe MS`.
Command parse_delay(const Words& words) {
    if (words.count != 4) {
        return with_words(words, 4, "delay");
    }
    const std::string_view call = words.word.at(2);
    Call which = Call::READ;
    if (call == "write") {
        which = Call::WRITE;
    } else if (call == "safe") {
        which = Call::SAFE;
    } else if (call != "read") {
        return error("delay takes read, write or safe");
    }
    const std::optional<std::uint32_t> millis = delay_ms(words.word.at(3));
    if (!millis) {
        return error("the delay is not 0 to " + std::to_string(MAX_DELAY_MS) +
                     " ms");
    }
    return SetDelay{.channel = named(words, 1), .call = which, .ms = *millis};
}

Command parse_words(const Words& words) {
    const std::string_view verb = words.word.at(0);
    if (words.count > 1 && !is_name(words.word.at(1))) {
        return error("the channel is not a name of 1 to 31 printable bytes");
    }
    if (verb == "set" || verb == "clear" || verb == "writes") {
        return parse_line_command(words, verb);
    }
    if (verb == "open" || verb == "calls") {
        return parse_channel_mode(words, verb);
    }
    if (verb == "delay") {
        return parse_delay(words);
    }
    if (verb == "report" || verb == "levels") {
        if (words.count != 2) {
            return with_words(words, 2, verb);
        }
        return Read{.channel = named(words, 1), .levels = verb == "levels"};
    }
    return error("no command " + printable(verb.substr(0, MAX_NAME_BYTES)));
}

}  // namespace

Command parse_command(std::string_view line) {
    if (line.size() > MAX_COMMAND_BYTES) {
        return error("the line is longer than 1024 bytes");
    }
    const Words words = split(line);
    if (words.count == 0) {
        return error("the line is empty");
    }
    return parse_words(words);
}

}  // namespace scada::io::sim
