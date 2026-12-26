// The bytes half of the golden vectors (driver interface contract 5.1,
// conformance test 5; D-242): each line of the shared file that carries
// `bytes=` and `binding=` is decoded by the Modbus protocol, its point
// compiled from the binding by the framework's compile step, and the raw
// value compared with the line's `raw=`. The rest of each line, from raw
// value to tag, is the framework's test of the same file.

#include "modbus_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

namespace scada::drv_modbus::test {
namespace {

using driver::RawKind;
using driver::RawValue;

constexpr int HEX = 16;
constexpr unsigned BYTE_MASK = 0xFFU;
constexpr std::size_t FUNCTION_AT = 7;

template <class T>
std::optional<T> number(std::string_view text, int base = 10) {
    if (base == HEX && (text.starts_with("0x") || text.starts_with("0X"))) {
        text.remove_prefix(2);
    }
    T value{};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || error != std::errc{} ||
        end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

// `signed:<width>:<decimal>` or `unsigned:<width>:<decimal or 0xhex>`
// after its kind.
std::optional<RawValue> integer_raw(bool is_signed, std::string_view rest) {
    const std::size_t second = rest.find(':');
    const std::optional<unsigned> width =
        number<unsigned>(rest.substr(0, second));
    const std::string_view digits = second == std::string_view::npos
                                        ? std::string_view{}
                                        : rest.substr(second + 1);
    if (!width) {
        return std::nullopt;
    }
    if (is_signed) {
        const std::optional<std::int64_t> value = number<std::int64_t>(digits);
        return value ? std::optional(driver::raw_signed(*value, *width))
                     : std::nullopt;
    }
    const std::optional<std::uint64_t> value =
        digits.starts_with("0x") ? number<std::uint64_t>(digits, HEX)
                                 : number<std::uint64_t>(digits);
    return value ? std::optional(driver::raw_unsigned(*value, *width))
                 : std::nullopt;
}

// `raw=` of the vectors' grammar (driver-vectors.txt).
std::optional<RawValue> raw_of(std::string_view text) {
    const std::size_t colon = text.find(':');
    const std::string_view kind = text.substr(0, colon);
    const std::string_view rest = colon == std::string_view::npos
                                      ? std::string_view{}
                                      : text.substr(colon + 1);
    if (kind == "signed" || kind == "unsigned") {
        return integer_raw(kind == "signed", rest);
    }
    if (kind == "float32") {
        const std::optional<std::uint32_t> bits =
            number<std::uint32_t>(rest, HEX);
        return bits ? std::optional(
                          driver::raw_float32(std::bit_cast<float>(*bits)))
                    : std::nullopt;
    }
    if (kind == "float64") {
        const std::optional<std::uint64_t> bits =
            number<std::uint64_t>(rest, HEX);
        return bits ? std::optional(
                          driver::raw_float64(std::bit_cast<double>(*bits)))
                    : std::nullopt;
    }
    if (kind == "bool") {
        return driver::raw_bool(rest == "1");
    }
    if (kind == "time") {
        const std::optional<std::int64_t> value = number<std::int64_t>(rest);
        return value ? std::optional(driver::raw_time(*value)) : std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::vector<std::byte>> bytes_of(std::string_view hex) {
    if (hex.size() % 2 != 0) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    for (std::size_t index = 0; index < hex.size(); index += 2) {
        const std::optional<unsigned> value =
            number<unsigned>(hex.substr(index, 2), HEX);
        if (!value) {
            return std::nullopt;
        }
        out.push_back(static_cast<std::byte>(*value));
    }
    return out;
}

// `{table:holding,register:0}` as the YAML flow map `table: holding,
// register: 0`.
std::string address_of(std::string_view binding) {
    std::string out;
    for (const char each : binding.substr(1, binding.size() - 2)) {
        out += each;
        if (each == ':' || each == ',') {
            out += ' ';
        }
    }
    return out;
}

// The decoded raw value of point 0 of `yaml`'s device for answer data
// `data`; nothing when the device does not compile, decode fails, or the
// value's kind is not the point's raw type, which processing refuses
// (DI 5.1; D-376).
std::optional<RawValue> decoded(const std::string& yaml,
                                const std::vector<std::byte>& data) {
    const Compiled compiled = compile_ok(yaml);
    const driver::CompiledDevice* device = first_device(compiled);
    if (device == nullptr || device->plan.by_group.at(1).empty()) {
        return std::nullopt;
    }
    const driver::Request& request =
        device->plan.requests.at(device->plan.by_group.at(1).front());
    const ModbusProtocol protocol;
    driver::ChannelState channel;
    driver::Attempt attempt;
    std::array<std::byte, MAX_TCP_FRAME_BYTES> sent_bytes{};
    driver::TxBuffer buffer{.bytes = sent_bytes};
    const driver::EncodeResult sent =
        protocol.encode(*device, channel, request, attempt, buffer);
    if (sent.kind != driver::EncodeResult::Kind::OK) {
        return std::nullopt;
    }
    std::vector<std::byte> frame{
        std::byte{0},
        static_cast<std::byte>(attempt.transaction_id & BYTE_MASK),
        std::byte{0},
        std::byte{0},
        std::byte{0},
        static_cast<std::byte>(3 + data.size()),
        static_cast<std::byte>(request.unit_id),
        sent_bytes.at(FUNCTION_AT),
        static_cast<std::byte>(data.size())};
    frame.insert(frame.end(), data.begin(), data.end());
    std::array<driver::DeliveredSample, 4> storage{};
    driver::SampleSink sink(storage);
    driver::DeviceState state;
    if (protocol.decode(*device, state, request, attempt, frame, sink).kind !=
            driver::DecodeResult::Kind::SAMPLES ||
        sink.samples().size() != 1 ||
        sink.samples().front().sample.raw.kind !=
            device->points.at(0).rules.raw_kind) {
        return std::nullopt;
    }
    return sink.samples().front().sample.raw;
}

// The fields of a raw value that its kind makes meaningful (raw_value.h).
std::tuple<RawKind, unsigned, std::uint64_t, std::uint64_t> fields_of(
    const RawValue& raw) {
    std::uint64_t number = raw.number_u;
    if (raw.kind == RawKind::SIGNED || raw.kind == RawKind::TIME) {
        number = std::bit_cast<std::uint64_t>(raw.number_i);
    } else if (raw.kind == RawKind::FLOAT) {
        number = std::bit_cast<std::uint64_t>(raw.number_f);
    }
    return {raw.kind, raw.width, raw.pattern, number};
}

void expect_same(const RawValue& got, const RawValue& want, int line) {
    EXPECT_EQ(fields_of(got), fields_of(want)) << "line " << line;
}

// `raw_pattern=<width>:<0xhex>`: the width and pattern of a raw value
// whose pattern is not its number (mod10k, epoch, datetime), put on
// `want`; false when it does not parse.
bool take_pattern(std::string_view text, RawValue& want) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    const std::optional<unsigned> width =
        number<unsigned>(text.substr(0, colon));
    const std::optional<std::uint64_t> pattern =
        number<std::uint64_t>(text.substr(colon + 1), HEX);
    if (!width || !pattern || *width == 0 || *width > driver::RAW_MAX_WIDTH) {
        return false;
    }
    want.width = static_cast<std::uint8_t>(*width);
    want.pattern = *pattern;
    return true;
}

// The value of field `key=` of `line`, or empty.
std::string field(const std::string& line, std::string_view key) {
    std::istringstream words(line);
    std::string word;
    while (words >> word) {
        if (word.starts_with(key) && word.size() > key.size() &&
            word[key.size()] == '=') {
            return word.substr(key.size() + 1);
        }
    }
    return {};
}

// The raw value of `line`: its `raw=`, with the width and pattern of its
// `raw_pattern=` when it has one; nothing when either does not parse.
std::optional<RawValue> want_of(const std::string& line) {
    std::optional<RawValue> want = raw_of(field(line, "raw"));
    const std::string pattern = field(line, "raw_pattern");
    if (want && !pattern.empty() && !take_pattern(pattern, *want)) {
        return std::nullopt;
    }
    return want;
}

// A device whose point 0 has `line`'s `point_keys=` and `binding=`.
std::string yaml_of(const std::string& line) {
    const std::string keys = field(line, "point_keys");
    return one_device("        - { name: p, " +
                      (keys.empty() ? std::string() : address_of(keys) + ", ") +
                      "address: { " + address_of(field(line, "binding")) +
                      " } }\n");
}

TEST(Golden, TheBytesOfEveryModbusVectorDecodeToItsRawValue) {
    std::ifstream input(SCADA_DRIVER_VECTORS);
    ASSERT_TRUE(input.good()) << SCADA_DRIVER_VECTORS;
    std::string line;
    int number_of_line = 0;
    int checked = 0;
    while (std::getline(input, line)) {
        ++number_of_line;
        if (!line.starts_with("sample ") || field(line, "binding").empty()) {
            continue;
        }
        const std::optional<RawValue> want = want_of(line);
        const std::optional<std::vector<std::byte>> data =
            bytes_of(field(line, "bytes"));
        ASSERT_TRUE(want.has_value() && data.has_value())
            << "line " << number_of_line << " does not parse";
        const std::string yaml = yaml_of(line);
        const std::optional<RawValue> got =
            decoded(yaml, data.value_or(std::vector<std::byte>{}));
        ASSERT_TRUE(got.has_value()) << "line " << number_of_line;
        expect_same(got.value_or(RawValue{}), want.value_or(RawValue{}),
                    number_of_line);
        ++checked;
    }
    // Conformance test 5 asks for one vector with `word_order: little`; the
    // file has 23 Modbus vectors, one or more of every shape decoded today
    // (the C++ review of PR 319).
    EXPECT_GE(checked, 23);
}

}  // namespace
}  // namespace scada::drv_modbus::test
