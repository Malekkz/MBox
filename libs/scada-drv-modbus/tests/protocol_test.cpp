// Unit tests of the Modbus protocol's worker calls (driver interface
// contract 2.2, annex A; D-242): encode, frame_state and decode of the
// read path over TCP, on devices compiled by the framework's compile step.

#include "scada/driver/protocol.h"
#include "modbus_fixture.h"
#include "scada/common/large_allocator.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/raw_value.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, registers and values are the test data, each beside the rule it checks
namespace scada::drv_modbus::test {
namespace {

using driver::DecodeResult;
using driver::FrameState;
using driver::RawKind;
using driver::Request;

std::string point(std::string_view name, std::string_view address) {
    return "        - { name: " + std::string(name) + ", address: { " +
           std::string(address) + " } }\n";
}

// One exchange with a compiled device: a request, its attempt, the frame
// sent and the samples delivered.
class Exchange {
public:
    // `text_bytes`: the size of the channel's text buffer, at most twice
    // the frame.
    explicit Exchange(const driver::CompiledDevice& device,
                      std::size_t text_bytes = 2 * MAX_TCP_FRAME_BYTES)
        : device_(&device),
          sink_{storage_, std::span(text_).first(text_bytes)} {}

    driver::EncodeResult send(
        const Request& request,
        driver::Framing framing = driver::Framing::STREAM) {
        request_ = request;
        attempt_ = driver::Attempt{.framing = framing};
        return protocol_.encode(*device_, channel_, request_, attempt_, tx_);
    }

    [[nodiscard]] std::span<const std::byte> sent(std::size_t length) const {
        return std::span(tx_bytes_).first(length);
    }

    [[nodiscard]] std::uint16_t transaction_id() const {
        return static_cast<std::uint16_t>(attempt_.transaction_id);
    }

    [[nodiscard]] FrameState test(std::span<const std::byte> received) const {
        return protocol_.frame_state(request_, attempt_, received);
    }

    DecodeResult decode(std::span<const std::byte> frame) {
        sink_.clear();
        driver::DeviceState state;
        return protocol_.decode(*device_, state, request_, attempt_, frame,
                                sink_);
    }

    [[nodiscard]] std::span<const driver::DeliveredSample> samples() const {
        return sink_.samples();
    }

    // The answer to the request sent: header, function, byte count, data.
    [[nodiscard]] std::vector<std::byte> answer(
        std::initializer_list<unsigned> data) const {
        const auto function = std::to_integer<std::uint8_t>(tx_bytes_.at(7));
        std::vector<std::byte> frame{
            static_cast<std::byte>(transaction_id() >> 8U),
            static_cast<std::byte>(transaction_id() & 0xFFU),
            std::byte{0},
            std::byte{0},
            std::byte{0},
            static_cast<std::byte>(3 + data.size()),
            static_cast<std::byte>(request_.unit_id),
            std::byte{function},
            static_cast<std::byte>(data.size())};
        for (const unsigned value : data) {
            frame.push_back(static_cast<std::byte>(value));
        }
        return frame;
    }

    [[nodiscard]] std::vector<std::byte> exception(unsigned code) const {
        const auto function = std::to_integer<std::uint8_t>(tx_bytes_.at(7));
        return {static_cast<std::byte>(transaction_id() >> 8U),
                static_cast<std::byte>(transaction_id() & 0xFFU),
                std::byte{0},
                std::byte{0},
                std::byte{0},
                std::byte{3},
                static_cast<std::byte>(request_.unit_id),
                static_cast<std::byte>(function | EXCEPTION_BIT),
                static_cast<std::byte>(code)};
    }

    driver::ChannelState& channel() { return channel_; }
    driver::Attempt& attempt() { return attempt_; }

private:
    const driver::CompiledDevice* device_;
    ModbusProtocol protocol_;
    driver::ChannelState channel_;
    Request request_;
    driver::Attempt attempt_;
    std::array<std::byte, MAX_TCP_FRAME_BYTES> tx_bytes_{};
    driver::TxBuffer tx_{.bytes = tx_bytes_};
    std::array<driver::DeliveredSample, 32> storage_{};
    // The channel's decode text buffer (DI 2.2), as large as a device that
    // converts text declares.
    std::array<std::byte, 2 * MAX_TCP_FRAME_BYTES> text_{};
    driver::SampleSink sink_;
};

// The planned request of the device that reads `point`.
const Request& request_of(const driver::CompiledDevice& device,
                          std::uint32_t point) {
    for (const LargeVector<std::uint32_t>& group : device.plan.by_group) {
        for (const std::uint32_t index : group) {
            const Request& request = device.plan.requests.at(index);
            if (std::find(request.points.begin(), request.points.end(),
                          point) != request.points.end()) {
                return request;
            }
        }
    }
    ADD_FAILURE() << "no request reads point " << point;
    return device.plan.requests.front();
}

// The sample of `point` in the last delivery; a failure of the test, and a
// default value, when there is none.
driver::RawValue sample_of(const Exchange& exchange, std::uint32_t point) {
    for (const driver::DeliveredSample& sample : exchange.samples()) {
        if (sample.point == point) {
            return sample.sample.raw;
        }
    }
    ADD_FAILURE() << "no sample of point " << point;
    return driver::RawValue{};
}

TEST(SpaceName, EachTableIsNamedAsTheConfigurationNamesIt) {
    // D-322: `driver-side-effect-lost` names a range's table as CS `read:`
    // and `address` do; a space that is no table has no name.
    const ModbusProtocol protocol;
    EXPECT_EQ(protocol.space_name(static_cast<std::uint32_t>(Table::COIL)),
              "coil");
    EXPECT_EQ(protocol.space_name(static_cast<std::uint32_t>(Table::DISCRETE)),
              "discrete");
    EXPECT_EQ(protocol.space_name(static_cast<std::uint32_t>(Table::INPUT)),
              "input");
    EXPECT_EQ(protocol.space_name(static_cast<std::uint32_t>(Table::HOLDING)),
              "holding");
    EXPECT_EQ(protocol.space_name(TABLES), "");
}

TEST(Encode, AReadIsTheFrameOfItsTableFunctionWithTheChannelsNextId) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: input, register: 300") +
                              point("b", "table: input, register: 301")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    for (std::uint32_t skip = 0; skip < 0x10002; ++skip) {
        (void)exchange.channel().take_transaction_id();
    }
    const driver::EncodeResult result = exchange.send(request_of(*device, 0));
    ASSERT_EQ(result.kind, driver::EncodeResult::Kind::OK);
    ASSERT_EQ(result.length, READ_REQUEST_BYTES);
    EXPECT_EQ(result.expected_max, 9U + 4U);
    // The counter's low 16 bits: 0x10002 wraps to 2.
    const std::vector<std::byte> sent(exchange.sent(result.length).begin(),
                                      exchange.sent(result.length).end());
    const std::vector<std::byte> want{
        std::byte{0x00}, std::byte{0x02}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x06}, std::byte{0x01}, std::byte{0x04},
        std::byte{0x01}, std::byte{0x2C}, std::byte{0x00}, std::byte{0x02}};
    EXPECT_EQ(sent, want);
    EXPECT_EQ(exchange.attempt().transaction_id, 2U);
}

TEST(Encode, Function3ReadsTheInputTableOfADeviceWithout4) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: input, register: 1"),
                              "        functions: [3]\n"
                              "        read: { input_as_holding: true }\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    const driver::EncodeResult result = exchange.send(request_of(*device, 0));
    ASSERT_EQ(result.kind, driver::EncodeResult::Kind::OK);
    EXPECT_EQ(std::to_integer<unsigned>(exchange.sent(result.length)[7]), 3U);
    // The answer must echo function 3.
    const std::vector<std::byte> answer = exchange.answer({0x00, 0x05});
    EXPECT_EQ(exchange.test(answer).kind, FrameState::Kind::COMPLETE);
}

// Writes: write_test.cpp.

// An `rtu` channel's device: unit 1, one holding register at 1.
constexpr std::string_view RTU_CHANNEL = "type: rtu, device: /dev/ttyS1";

std::vector<std::byte> with_crc(std::initializer_list<unsigned> values) {
    std::vector<std::byte> frame;
    for (const unsigned value : values) {
        frame.push_back(static_cast<std::byte>(value));
    }
    const std::uint16_t crc = crc16(frame);
    frame.push_back(static_cast<std::byte>(crc & 0xFFU));
    frame.push_back(static_cast<std::byte>(crc >> 8U));
    return frame;
}

TEST(Encode, OnASerialLineAReadIsAnRtuFrameWithNoTransactionId) {
    const Compiled compiled = compile_ok(
        one_device(point("a", "table: holding, register: 1"), {}, RTU_CHANNEL));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    const driver::EncodeResult result =
        exchange.send(request_of(*device, 0), driver::Framing::SERIAL);
    ASSERT_EQ(result.kind, driver::EncodeResult::Kind::OK);
    EXPECT_EQ(std::vector<std::byte>(exchange.sent(result.length).begin(),
                                     exchange.sent(result.length).end()),
              with_crc({0x01, 0x03, 0x00, 0x01, 0x00, 0x01}));
    // The longest answer: unit, function, byte count, one register, CRC.
    EXPECT_EQ(result.expected_max, 7U);
    EXPECT_EQ(exchange.attempt().transaction_id, 0U);
    // No transaction id was taken from the channel.
    EXPECT_EQ(exchange.channel().take_transaction_id(), 0U);
    // The answer, decoded as on TCP.
    const std::vector<std::byte> answer =
        with_crc({0x01, 0x03, 0x02, 0x01, 0x2C});
    const FrameState state = exchange.test(answer);
    EXPECT_EQ(state.kind, FrameState::Kind::COMPLETE);
    EXPECT_EQ(state.length, answer.size());
    EXPECT_EQ(exchange.decode(answer).kind, DecodeResult::Kind::SAMPLES);
    ASSERT_EQ(exchange.samples().size(), 1U);
    // An exception answer is the read's outcome of annex A.
    EXPECT_EQ(exchange.decode(with_crc({0x01, 0x83, 0x02})).kind,
              DecodeResult::Kind::SPLIT);
    // Another unit's answer is dropped; a damaged one is broken.
    EXPECT_EQ(exchange.test(with_crc({0x02, 0x03, 0x02, 0x00, 0x07})).kind,
              FrameState::Kind::STALE);
    std::vector<std::byte> damaged = answer;
    damaged.back() ^= std::byte{0x01};
    EXPECT_EQ(exchange.test(damaged).kind, FrameState::Kind::BROKEN);
    EXPECT_EQ(exchange.decode(damaged).kind, DecodeResult::Kind::BROKEN);
}

TEST(Encode, OnRtuOverTcpTheFrameIsRtuAndCarriesNoTransactionId) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1"), {},
                              "type: rtu_over_tcp, host: 192.0.2.1"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    const driver::EncodeResult result = exchange.send(
        request_of(*device, 0), driver::Framing::SERIAL_OVER_STREAM);
    ASSERT_EQ(result.kind, driver::EncodeResult::Kind::OK);
    EXPECT_EQ(std::vector<std::byte>(exchange.sent(result.length).begin(),
                                     exchange.sent(result.length).end()),
              with_crc({0x01, 0x03, 0x00, 0x01, 0x00, 0x01}));
    EXPECT_EQ(exchange.attempt().transaction_id, 0U);
    EXPECT_EQ(exchange.test(with_crc({0x01, 0x03, 0x02, 0x01, 0x2C})).kind,
              FrameState::Kind::COMPLETE);
}

TEST(Encode, InRtuFramingOnlyUnits1To247AreSent) {
    const Compiled compiled = compile_ok(
        one_device(point("a", "table: holding, register: 1"), {}, RTU_CHANNEL));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    struct Case {
        std::uint32_t unit;
        driver::Framing framing;
        driver::EncodeResult::Kind kind;
    };
    using enum driver::EncodeResult::Kind;
    for (const Case& each :
         {Case{0, driver::Framing::SERIAL, REFUSED},
          Case{1, driver::Framing::SERIAL, OK},
          Case{247, driver::Framing::SERIAL, OK},
          Case{248, driver::Framing::SERIAL, REFUSED},
          Case{255, driver::Framing::SERIAL, REFUSED},
          // `rtu_over_tcp` too (CS A.1, 0.24; the owner's ruling on #106).
          Case{0, driver::Framing::SERIAL_OVER_STREAM, REFUSED},
          Case{1, driver::Framing::SERIAL_OVER_STREAM, OK},
          Case{247, driver::Framing::SERIAL_OVER_STREAM, OK},
          Case{248, driver::Framing::SERIAL_OVER_STREAM, REFUSED},
          Case{255, driver::Framing::SERIAL_OVER_STREAM, REFUSED},
          // TCP keeps annex A's 0 to 255.
          Case{0, driver::Framing::STREAM, OK},
          Case{255, driver::Framing::STREAM, OK},
          Case{256, driver::Framing::STREAM, REFUSED}}) {
        Request request = request_of(*device, 0);
        request.unit_id = each.unit;
        Exchange exchange(*device);
        EXPECT_EQ(exchange.send(request, each.framing).kind, each.kind)
            << each.unit << " " << static_cast<int>(each.framing);
    }
}

TEST(Encode, AFramingThisProtocolDoesNotKnowIsRefused) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    EXPECT_EQ(exchange.send(request_of(*device, 0), driver::Framing{}).kind,
              driver::EncodeResult::Kind::REFUSED);
    EXPECT_EQ(exchange.test(with_crc({0x01, 0x03, 0x02, 0x01, 0x2C})).kind,
              FrameState::Kind::BROKEN);
}

TEST(DeviceCaps, AnRtuFrameIsAtMost256BytesAndATcpFrame260) {
    const ModbusProtocol protocol;
    for (const std::string_view channel :
         {RTU_CHANNEL,
          std::string_view("type: rtu_over_tcp, host: 192.0.2.1")}) {
        const Compiled compiled = compile_ok(
            one_device(point("a", "table: holding, register: 1"), {}, channel));
        const driver::CompiledDevice* device = first_device(compiled);
        ASSERT_NE(device, nullptr);
        EXPECT_EQ(protocol.device_caps(*device).max_frame_bytes, 256U)
            << channel;
    }
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(protocol.device_caps(*device).max_frame_bytes, 260U);
}

TEST(FrameState, TheAnswerMustCarryTheAttemptsTransactionId) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    (void)exchange.send(request_of(*device, 0));
    const std::vector<std::byte> first = exchange.answer({0x12, 0x34});
    (void)exchange.send(request_of(*device, 0));  // a retry: a new id
    const FrameState stale = exchange.test(first);
    EXPECT_EQ(stale.kind, FrameState::Kind::STALE);
    EXPECT_EQ(stale.length, first.size());
    EXPECT_EQ(exchange.test(exchange.answer({0x12, 0x34})).kind,
              FrameState::Kind::COMPLETE);
}

TEST(Decode, RegisterValuesInEachOrder) {
    const Compiled compiled = compile_ok(one_device(
        point("u16", "table: holding, register: 0") +
        point("i16", "table: holding, register: 1, type: int16") +
        point("u32", "table: holding, register: 2, type: uint32") +
        point("u32le",
              "table: holding, register: 4, type: uint32, word_order: "
              "little") +
        point("u16bs", "table: holding, register: 6, byte_order: little") +
        point("f32",
              "table: holding, register: 7, type: float32, word_order: "
              "little") +
        point("i64", "table: holding, register: 9, type: int64") +
        point("f64", "table: holding, register: 13, type: float64")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    const Request& request = request_of(*device, 0);
    ASSERT_EQ(request.count, 17U);
    Exchange exchange(*device);
    ASSERT_EQ(exchange.send(request).kind, driver::EncodeResult::Kind::OK);
    // 1.5f is 0x3FC00000; -2.25 is 0xC002000000000000.
    const std::vector<std::byte> frame = exchange.answer({
        0x12, 0x34,              // u16
        0xFF, 0xFE,              // i16 -2
        0x00, 0x01, 0x00, 0x02,  // u32 0x00010002
        0x00, 0x02, 0x00, 0x01,  // u32le 0x00010002
        0x34, 0x12,              // u16bs 0x1234
        0x00, 0x00, 0x3F, 0xC0,  // f32 1.5, words swapped
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFD,  // i64 -3
        0xC0, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // f64 -2.25
    });
    ASSERT_EQ(exchange.test(frame).kind, FrameState::Kind::COMPLETE);
    ASSERT_EQ(exchange.decode(frame).kind, DecodeResult::Kind::SAMPLES);
    EXPECT_EQ(exchange.samples().size(), 8U);
    EXPECT_EQ(sample_of(exchange, 0).number_u, 0x1234U);
    EXPECT_EQ(sample_of(exchange, 0).width, 16U);
    EXPECT_EQ(sample_of(exchange, 1).number_i, -2);
    EXPECT_EQ(sample_of(exchange, 1).pattern, 0xFFFEU);
    EXPECT_EQ(sample_of(exchange, 2).number_u, 0x00010002U);
    EXPECT_EQ(sample_of(exchange, 3).number_u, 0x00010002U);
    EXPECT_EQ(sample_of(exchange, 3).pattern, 0x00010002U);
    EXPECT_EQ(sample_of(exchange, 4).number_u, 0x1234U);
    EXPECT_EQ(sample_of(exchange, 5).kind, RawKind::FLOAT);
    EXPECT_EQ(sample_of(exchange, 5).number_f, 1.5);
    EXPECT_EQ(sample_of(exchange, 5).pattern, 0x3FC00000U);
    EXPECT_EQ(sample_of(exchange, 6).number_i, -3);
    EXPECT_EQ(sample_of(exchange, 7).number_f, -2.25);
    EXPECT_EQ(sample_of(exchange, 7).width, 64U);
}

TEST(Decode, BitsFieldsAndBytesOfARegister) {
    const Compiled compiled = compile_ok(one_device(
        point("b0", "table: holding, register: 0, bit: 0") +
            point("b15", "table: holding, register: 0, bit: 15") +
            point("f",
                  "table: holding, register: 1, type: int16, field: [4, "
                  "7]") +
            point("hi",
                  "table: holding, register: 2, type: uint8, byte: "
                  "high") +
            point("lo", "table: holding, register: 3, type: int8, byte: low") +
            point("on", "table: holding, register: 4, type: bool"),
        "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    ASSERT_EQ(exchange.send(request_of(*device, 0)).kind,
              driver::EncodeResult::Kind::OK);
    const std::vector<std::byte> frame = exchange.answer({
        0x80, 0x01,  // b0 and b15 set
        0x00, 0xA0,  // field [4, 7] = 0b1010: -6 signed
        0xAB, 0xCD,  // high byte 0xAB
        0xAB, 0xFE,  // low byte -2
        0x00, 0x02,  // a whole-register bool: any bit is true
    });
    ASSERT_EQ(exchange.decode(frame).kind, DecodeResult::Kind::SAMPLES);
    EXPECT_EQ(sample_of(exchange, 0).number_u, 1U);
    EXPECT_EQ(sample_of(exchange, 1).number_u, 1U);
    EXPECT_EQ(sample_of(exchange, 2).number_i, -6);
    EXPECT_EQ(sample_of(exchange, 2).width, 4U);
    EXPECT_EQ(sample_of(exchange, 2).pattern, 0xAU);
    EXPECT_EQ(sample_of(exchange, 3).number_u, 0xABU);
    EXPECT_EQ(sample_of(exchange, 4).number_i, -2);
    EXPECT_EQ(sample_of(exchange, 4).width, 8U);
    EXPECT_EQ(sample_of(exchange, 5).kind, RawKind::BOOL);
    EXPECT_EQ(sample_of(exchange, 5).number_u, 1U);
    EXPECT_EQ(sample_of(exchange, 5).pattern, 2U);
}

TEST(Decode, MsbZeroCountsBitsFromTheTop) {
    const Compiled compiled = compile_ok(
        one_device(point("b0", "table: holding, register: 0, bit: 0"),
                   "        bit_order: msb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    ASSERT_EQ(exchange.send(request_of(*device, 0)).kind,
              driver::EncodeResult::Kind::OK);
    ASSERT_EQ(exchange.decode(exchange.answer({0x80, 0x00})).kind,
              DecodeResult::Kind::SAMPLES);
    EXPECT_EQ(sample_of(exchange, 0).number_u, 1U);
    ASSERT_EQ(exchange.decode(exchange.answer({0x00, 0x01})).kind,
              DecodeResult::Kind::SAMPLES);
    EXPECT_EQ(sample_of(exchange, 0).number_u, 0U);
}

TEST(Decode, CoilsAreBitsLeastSignificantFirst) {
    std::string points;
    for (unsigned index = 0; index < 10; ++index) {
        points += point("c" + std::to_string(index),
                        "table: coil, register: " + std::to_string(20 + index));
    }
    const Compiled compiled = compile_ok(one_device(points));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    const driver::EncodeResult sent = exchange.send(request_of(*device, 0));
    ASSERT_EQ(sent.kind, driver::EncodeResult::Kind::OK);
    EXPECT_EQ(std::to_integer<unsigned>(exchange.sent(sent.length)[7]), 1U);
    ASSERT_EQ(exchange.decode(exchange.answer({0xCD, 0x02})).kind,
              DecodeResult::Kind::SAMPLES);
    const std::array<unsigned, 10> want{1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
    for (std::uint32_t index = 0; index < want.size(); ++index) {
        EXPECT_EQ(sample_of(exchange, index).number_u, want.at(index)) << index;
    }
}

struct ExceptionCase {
    unsigned code;
    DecodeResult::Kind kind;
};

// Annex A's table, and codes it does not name.
constexpr std::array<ExceptionCase, 11> EXCEPTION_CASES{{
    {0x01, DecodeResult::Kind::ABSENT},
    {0x02, DecodeResult::Kind::SPLIT},
    {0x03, DecodeResult::Kind::ABSENT},
    {0x04, DecodeResult::Kind::DEVICE_INVALID},
    {0x06, DecodeResult::Kind::BUSY},
    {0x0A, DecodeResult::Kind::UNREACHABLE},
    {0x0B, DecodeResult::Kind::TARGET_SILENT},
    {0x05, DecodeResult::Kind::DEVICE_INVALID},
    {0x08, DecodeResult::Kind::DEVICE_INVALID},
    {0x00, DecodeResult::Kind::DEVICE_INVALID},
    {0xFF, DecodeResult::Kind::DEVICE_INVALID},
}};

void expect_exception(Exchange& exchange, const ExceptionCase& one) {
    const std::vector<std::byte> frame = exchange.exception(one.code);
    EXPECT_EQ(exchange.test(frame).kind, FrameState::Kind::COMPLETE);
    const DecodeResult result = exchange.decode(frame);
    EXPECT_EQ(result.kind, one.kind) << one.code;
    // The code itself, on every result: 04 and an unnamed code both give
    // DEVICE_INVALID and stay apart only by it.
    EXPECT_EQ(result.raw, one.code) << one.code;
    // 04 alone refuses service (2.2, DI 0.19; D-278).
    EXPECT_EQ(driver::refuses_service(result), one.code == 0x04) << one.code;
    EXPECT_TRUE(exchange.samples().empty());
}

TEST(Decode, EachExceptionCodeIsTheDecodeResultOfAnnexA) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    ASSERT_EQ(exchange.send(request_of(*device, 0)).kind,
              driver::EncodeResult::Kind::OK);
    for (const ExceptionCase& one : EXCEPTION_CASES) {
        expect_exception(exchange, one);
    }
}

TEST(Decode, AFrameThatIsNotTheAnswerIsBroken) {
    const Compiled compiled =
        compile_ok(one_device(point("a", "table: holding, register: 1")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    Exchange exchange(*device);
    ASSERT_EQ(exchange.send(request_of(*device, 0)).kind,
              driver::EncodeResult::Kind::OK);
    std::vector<std::byte> frame = exchange.answer({0x00, 0x01});
    frame[6] = std::byte{9};  // another unit
    EXPECT_EQ(exchange.test(frame).kind, FrameState::Kind::BROKEN);
    EXPECT_EQ(exchange.decode(frame).kind, DecodeResult::Kind::BROKEN);
    EXPECT_TRUE(exchange.samples().empty());
    frame = exchange.answer({0x00, 0x01, 0x00});  // a byte too many
    EXPECT_EQ(exchange.decode(frame).kind, DecodeResult::Kind::BROKEN);
}

// --- The shapes of slice b-2 -----------------------------------------------

// The sample of point 0 after an answer of `data` to the request reading it.
driver::RawSample first_sample(const driver::CompiledDevice& device,
                               std::initializer_list<unsigned> data) {
    Exchange exchange(device);
    if (exchange.send(request_of(device, 0)).kind !=
        driver::EncodeResult::Kind::OK) {
        ADD_FAILURE() << "not encoded";
        return {};
    }
    const std::vector<std::byte> frame = exchange.answer(data);
    if (exchange.decode(frame).kind != DecodeResult::Kind::SAMPLES ||
        exchange.samples().empty()) {
        ADD_FAILURE() << "no samples";
        return {};
    }
    return exchange.samples().front().sample;
}

TEST(Decode, PartsAreJoinedMostSignificantFirst) {
    const Compiled compiled = compile_ok(one_device(
        point("p",
              "table: holding, parts: [ { register: 31 }, { register: 30 } ], "
              "type: uint32")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // Register 30 holds 0x5678, 31 holds 0x1234: the value is 0x12345678.
    const driver::RawSample sample =
        first_sample(*device, {0x56, 0x78, 0x12, 0x34});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.raw.number_u, 0x12345678U);
}

TEST(Decode, AModuloTenThousandValueAndADigitOutOfRange) {
    const Compiled compiled = compile_ok(one_device(
        point("e",
              "table: input, register: 0, type: mod10k, count: 3, word_order: "
              "little")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // Least significant first: 1234, 5678, 12 is 12 5678 1234.
    driver::RawSample sample =
        first_sample(*device, {0x04, 0xD2, 0x16, 0x2E, 0x00, 0x0C});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.raw.number_u, 1256781234U);
    sample = first_sample(*device, {0x27, 0x10, 0x00, 0x00, 0x00, 0x00});
    EXPECT_EQ(sample.outcome, driver::Outcome::DEVICE_INVALID);
    EXPECT_EQ(sample.mark.quality, tag::Quality::BAD);
    EXPECT_EQ(sample.mark.flags, tag::to_raw(tag::QualityFlag::OUT_OF_RANGE));
}

TEST(Decode, AnEpochInItsResolution) {
    Compiled compiled = compile_ok(
        one_device(point("t",
                         "table: input, register: 40, type: epoch, width: 32, "
                         "resolution: 1s")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // 0x65000000 s since 1970.
    driver::RawSample sample = first_sample(*device, {0x65, 0x00, 0x00, 0x00});
    EXPECT_EQ(sample.raw.kind, RawKind::TIME);
    EXPECT_EQ(sample.raw.number_i, std::int64_t{0x65000000} * 1'000'000'000);
    compiled = compile_ok(
        one_device(point("t",
                         "table: input, register: 40, type: epoch, width: 64, "
                         "resolution: 1ms")));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    sample =
        first_sample(*device, {0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});
    EXPECT_EQ(sample.outcome, driver::Outcome::DEVICE_INVALID);
}

// The step of `resolution` scales the count: 1 ms and a count of
// nanoseconds, besides the 1 s above (the C++ review of PR 315).
TEST(Decode, AnEpochOfMillisecondsAndOfNanosecondSteps) {
    Compiled compiled = compile_ok(
        one_device(point("t",
                         "table: input, register: 40, type: epoch, width: 32, "
                         "resolution: 1ms")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // 1,500 ms.
    driver::RawSample sample = first_sample(*device, {0x00, 0x00, 0x05, 0xDC});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.raw.number_i, 1'500'000'000);
    compiled = compile_ok(
        one_device(point("t",
                         "table: input, register: 40, type: epoch, width: 32, "
                         "resolution: 100ns")));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // 7 steps of 100 ns.
    sample = first_sample(*device, {0x00, 0x00, 0x00, 0x07});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.raw.number_i, 700);
}

// Each field outside its range is DEVICE_INVALID: a two-digit year above
// 99, a year outside 1678 to 2261 (the INT64 nanoseconds), an hour above
// 23 (the C++ review of PR 315).
TEST(Decode, ADatetimeFieldOutOfItsRangeIsInvalid) {
    Compiled compiled = compile_ok(one_device(
        point("t",
              "table: holding, register: 100, type: datetime, fields: [year2, "
              "month, day, hour]")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(
        first_sample(*device, {0x00, 99, 0x00, 1, 0x00, 1, 0x00, 23}).outcome,
        driver::Outcome::VALUE);
    EXPECT_EQ(
        first_sample(*device, {0x00, 100, 0x00, 1, 0x00, 1, 0x00, 0}).outcome,
        driver::Outcome::DEVICE_INVALID);
    EXPECT_EQ(
        first_sample(*device, {0x00, 24, 0x00, 1, 0x00, 1, 0x00, 24}).outcome,
        driver::Outcome::DEVICE_INVALID);
    compiled = compile_ok(one_device(
        point("t",
              "table: holding, register: 100, type: datetime, fields: [year, "
              "month, day]")));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // 1678 and 2261 are the first and last years; 1677 and 2262 are out.
    EXPECT_EQ(first_sample(*device, {0x06, 0x8E, 0x00, 1, 0x00, 1}).outcome,
              driver::Outcome::VALUE);
    EXPECT_EQ(first_sample(*device, {0x06, 0x8D, 0x00, 1, 0x00, 1}).outcome,
              driver::Outcome::DEVICE_INVALID);
    EXPECT_EQ(first_sample(*device, {0x08, 0xD5, 0x00, 1, 0x00, 1}).outcome,
              driver::Outcome::VALUE);
    EXPECT_EQ(first_sample(*device, {0x08, 0xD6, 0x00, 1, 0x00, 1}).outcome,
              driver::Outcome::DEVICE_INVALID);
}

TEST(Decode, ADatetimeAndADayThatDoesNotExist) {
    const Compiled compiled = compile_ok(one_device(
        point("t",
              "table: holding, register: 100, type: datetime, fields: [year2, "
              "month, day, hour, minute, second, ms]")));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    // 2024-02-29 13:45:30.250 is 1709214330 s and 250 ms since 1970.
    driver::RawSample sample =
        first_sample(*device, {0x00, 24, 0x00, 2, 0x00, 29, 0x00, 13, 0x00, 45,
                               0x00, 30, 0x00, 0xFA});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.raw.number_i, 1'709'214'330'250'000'000);
    // 2023-02-29 is not a day.
    sample = first_sample(*device, {0x00, 23, 0x00, 2, 0x00, 29, 0x00, 13, 0x00,
                                    45, 0x00, 30, 0x00, 0x00});
    EXPECT_EQ(sample.outcome, driver::Outcome::DEVICE_INVALID);
}

// --- string and bytes (CS A.2; D-256) --------------------------------------

// The outcome and text of point 0 of `address`'s device for answer data
// `data`, taken while the frame and the text buffer hold it.
struct StringSample {
    driver::Outcome outcome = driver::Outcome::COMM_FAIL;
    std::string text;
    bool views_frame = false;  // the text lies in the answer's frame
};

StringSample string_sample(std::string_view address,
                           std::initializer_list<unsigned> data,
                           std::size_t text_bytes = 2 * MAX_TCP_FRAME_BYTES) {
    const Compiled compiled = compile_ok(one_device(point("s", address)));
    const driver::CompiledDevice* device = first_device(compiled);
    if (device == nullptr) {
        ADD_FAILURE() << "no device";
        return {};
    }
    Exchange exchange(*device, text_bytes);
    if (exchange.send(request_of(*device, 0)).kind !=
        driver::EncodeResult::Kind::OK) {
        ADD_FAILURE() << "not encoded";
        return {};
    }
    const std::vector<std::byte> frame = exchange.answer(data);
    if (exchange.decode(frame).kind != DecodeResult::Kind::SAMPLES ||
        exchange.samples().empty()) {
        ADD_FAILURE() << "no samples";
        return {};
    }
    const driver::RawSample& sample = exchange.samples().front().sample;
    StringSample out;
    out.outcome = sample.outcome;
    for (const std::byte each : sample.raw.bytes) {
        out.text.push_back(static_cast<char>(each));
    }
    const std::less<> before;
    out.views_frame = !sample.raw.bytes.empty() &&
                      !before(sample.raw.bytes.data(), frame.data()) &&
                      !before(&frame.back(), sample.raw.bytes.data());
    return out;
}

// `ascii`, the default: a view of the frame; `padding: nul` strips the
// NULs at its end.
TEST(DecodeString, AsciiIsAViewOfTheFrameWithoutItsNulPadding) {
    const StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 8, padding: nul",
        {'P', 'u', 'm', 'p', ' ', '1', 0, 0});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.text, "Pump 1");
    EXPECT_TRUE(sample.views_frame);
}

// `padding: space` strips the spaces at the end only; `padding: nul` keeps
// them.
TEST(DecodeString, OnlyTheConfiguredPaddingIsStripped) {
    StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 6, padding: space",
        {' ', 'A', 'B', ' ', ' ', ' '});
    EXPECT_EQ(sample.text, " AB");
    sample = string_sample(
        "table: holding, register: 0, type: string, length: 4, padding: nul",
        {'a', ' ', 0, 0});
    EXPECT_EQ(sample.text, "a ");
}

// Without `padding`, the NULs at the end are stripped, as with `padding:
// nul`, and nothing else (CS A.2 as of 0.20).
TEST(DecodeString, WithoutPaddingTheNulsAtTheEndAreStripped) {
    const StringSample sample =
        string_sample("table: holding, register: 0, type: string, length: 6",
                      {'a', 0, 'b', ' ', 0, 0});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.text, std::string("a\0b ", 4));
    EXPECT_TRUE(sample.views_frame);
}

// An odd length: the last register's low byte is not part of the value.
TEST(DecodeString, AnOddLengthEndsInTheHighByte) {
    const StringSample sample =
        string_sample("table: holding, register: 0, type: string, length: 3",
                      {'a', 'b', 'c', 'd'});
    EXPECT_EQ(sample.text, "abc");
}

// A byte above 127 is no ASCII: BAD with OUT_OF_RANGE.
TEST(DecodeString, AsciiAboveOneHundredTwentySevenIsInvalid) {
    const StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 2", {'a', 0xE9});
    EXPECT_EQ(sample.outcome, driver::Outcome::DEVICE_INVALID);
}

// `utf8` is a view as it stands; the framework checks it is UTF-8.
TEST(DecodeString, Utf8IsAViewAsItStands) {
    const StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 4, encoding: "
        "utf8, padding: nul",
        {'a', 0xC3, 0xA9, 0});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.text, "a\xC3\xA9");
    EXPECT_TRUE(sample.views_frame);
}

// `latin1` is converted to UTF-8 in the text buffer (DI 2.2).
TEST(DecodeString, Latin1IsConvertedInTheTextBuffer) {
    const StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 4, encoding: "
        "latin1",
        {'A', 0xE9, 'b', 0xFC});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.text,
              "A\xC3\xA9"
              "b\xC3\xBC");
    EXPECT_FALSE(sample.views_frame);
}

// `byte_order: little` swaps each register's bytes; `word_order: little`
// takes the registers last first. The text is then no view of the frame.
TEST(DecodeString, EachOrderIsApplied) {
    StringSample sample = string_sample(
        "table: holding, register: 0, type: string, length: 4, byte_order: "
        "little",
        {'b', 'a', 'd', 'c'});
    EXPECT_EQ(sample.text, "abcd");
    EXPECT_FALSE(sample.views_frame);
    sample = string_sample(
        "table: holding, register: 0, type: string, length: 4, word_order: "
        "little",
        {'c', 'd', 'a', 'b'});
    EXPECT_EQ(sample.text, "abcd");
}

// `bytes`: every byte as two lower-case hex digits, padding kept.
TEST(DecodeString, BytesAreShownAsHex) {
    const StringSample sample =
        string_sample("table: input, register: 0, type: bytes, length: 3",
                      {0x00, 0xAB, 0x20, 0x7F});
    EXPECT_EQ(sample.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(sample.text, "00ab20");
}

// Converted text that does not fit the text buffer is DEVICE_INVALID, BAD
// with OUT_OF_RANGE; text that just fits is a value (DI 2.2). `latin1`
// "AébÜ" takes 6 bytes: room for 4, one a byte, is not enough.
TEST(DecodeString, Latin1PastTheTextBufferIsInvalid) {
    constexpr std::string_view LATIN1 =
        "table: holding, register: 0, type: string, length: 4, encoding: "
        "latin1";
    constexpr std::size_t CONVERTED = 6;
    for (const std::size_t room :
         {std::size_t{0}, std::size_t{4}, CONVERTED - 1}) {
        EXPECT_EQ(string_sample(LATIN1, {'A', 0xE9, 'b', 0xDC}, room).outcome,
                  driver::Outcome::DEVICE_INVALID)
            << room;
    }
    const StringSample fits =
        string_sample(LATIN1, {'A', 0xE9, 'b', 0xDC}, CONVERTED);
    EXPECT_EQ(fits.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(fits.text,
              "A\xC3\xA9"
              "b\xC3\x9C");
}

// `bytes` of 3 bytes takes 6 hex digits: less room is DEVICE_INVALID.
TEST(DecodeString, HexPastTheTextBufferIsInvalid) {
    constexpr std::string_view BYTES =
        "table: input, register: 0, type: bytes, length: 3";
    constexpr std::size_t CONVERTED = 6;
    for (const std::size_t room :
         {std::size_t{0}, std::size_t{3}, CONVERTED - 1}) {
        EXPECT_EQ(string_sample(BYTES, {0x00, 0xAB, 0x20, 0x7F}, room).outcome,
                  driver::Outcome::DEVICE_INVALID)
            << room;
    }
    const StringSample fits =
        string_sample(BYTES, {0x00, 0xAB, 0x20, 0x7F}, CONVERTED);
    EXPECT_EQ(fits.outcome, driver::Outcome::VALUE);
    EXPECT_EQ(fits.text, "00ab20");
}

// A device with text that is no view of its frame declares twice its frame
// as its decoded-text bound, so its channel has a text buffer (DI 2.2); a
// device of plain strings keeps the default.
TEST(DecodeString, ConvertingDevicesDeclareTwiceTheFrame) {
    const ModbusProtocol protocol;
    const auto bound = [&protocol](std::string_view address) {
        const Compiled compiled = compile_ok(one_device(point("s", address)));
        const driver::CompiledDevice* device = first_device(compiled);
        return device == nullptr
                   ? std::size_t{0}
                   : protocol.device_caps(*device).max_decoded_text_bytes;
    };
    EXPECT_EQ(bound("table: holding, register: 0, type: string, length: 4"),
              0U);
    EXPECT_EQ(bound("table: holding, register: 0, type: string, length: 4, "
                    "encoding: latin1"),
              2 * MAX_TCP_FRAME_BYTES);
    EXPECT_EQ(bound("table: holding, register: 0, type: bytes, length: 4"),
              2 * MAX_TCP_FRAME_BYTES);
    EXPECT_EQ(bound("table: holding, register: 0, type: string, length: 4, "
                    "byte_order: little"),
              2 * MAX_TCP_FRAME_BYTES);
}

TEST(Decode, ADoublePointOfTwoBitsAndOneOfThreeInputs) {
    Compiled compiled = compile_ok(
        one_device(point("cb",
                         "on: { table: holding, register: 60, bit: 4 }, off: { "
                         "table: holding, register: 60, bit: 5 }"),
                   "        bit_order: lsb0\n"));
    const driver::CompiledDevice* device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(first_sample(*device, {0x00, 0x10}).raw.number_u, 2U);  // on
    EXPECT_EQ(first_sample(*device, {0x00, 0x20}).raw.number_u, 1U);  // off
    EXPECT_EQ(first_sample(*device, {0x00, 0x30}).raw.number_u, 3U);
    compiled = compile_ok(one_device(
        point("cb",
              "on: { table: discrete, register: 20 }, off: { table: discrete, "
              "register: 21 }, fault: { table: discrete, register: 22 }")));
    device = first_device(compiled);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(first_sample(*device, {0x01}).raw.number_u, 2U);
    EXPECT_EQ(first_sample(*device, {0x06}).raw.number_u, 3U);  // fault set
}

}  // namespace
}  // namespace scada::drv_modbus::test
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
