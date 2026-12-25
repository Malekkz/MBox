// Unit tests of the Modbus protocol's write path (driver interface contract
// 2.2, annex A; configuration schemas contract annex A.5; D-257): encode,
// frame_state and decode of the write lists `configure` compiles, on
// devices compiled by the framework's compile step.

#include "modbus_fixture.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the frames, registers and values are the test data, each beside the rule it checks
namespace scada::drv_modbus::test {
namespace {

using driver::DecodeResult;
using driver::EncodeResult;
using driver::FrameState;
using driver::Reason;
using driver::Request;
using driver::WriteList;
using driver::WriteStep;

constexpr std::string_view RW_KEYS = "access: rw, storage: volatile";

std::string point(std::string_view name, std::string_view address) {
    return "        - { name: " + std::string(name) + ", " +
           std::string(RW_KEYS) + ", address: { " + std::string(address) +
           " } }\n";
}

std::string output(std::string_view name, std::string_view kind,
                   std::string_view target) {
    return "  - { name: " + std::string(name) +
           ", area: a, safe_state: hold, kind: " + std::string(kind) +
           ", target: d1." + std::string(target) + " }\n";
}

std::string with_outputs(const std::string& points, const std::string& outputs,
                         std::string_view device_keys = {}) {
    return one_device(points, device_keys) + "outputs:\n" + outputs;
}

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

// One write exchange with a compiled device: the request the engine builds
// from a step (channel_engine_orders.cpp), its attempt with the raw value
// the framework sets, the frame sent and the answer's decode.
class WriteExchange {
public:
    explicit WriteExchange(const driver::CompiledDevice& device)
        : device_(&device) {}

    // Sends the first step of `list` of the device's first output, with
    // `value` for a step that carries the order's value.
    EncodeResult send(const WriteList& list, std::uint64_t value = 0) {
        const WriteStep& step = list.steps[0];
        request_ = Request{.kind = Request::Kind::WRITE,
                           .space = step.space,
                           .unit_id = step.unit_id,
                           .first = step.first,
                           .count = step.count,
                           .points = {device_->outputs.front().point}};
        attempt_ = driver::Attempt{};
        attempt_.write_pattern =
            step.carries == WriteStep::Carries::VALUE ? value : step.pattern;
        attempt_.write_width = step.width;
        return protocol_.encode(*device_, channel_, request_, attempt_, tx_);
    }

    [[nodiscard]] std::vector<std::byte> sent(std::size_t length) const {
        const auto used = std::span(tx_bytes_).first(length);
        return {used.begin(), used.end()};
    }

    [[nodiscard]] std::uint16_t transaction_id() const {
        return static_cast<std::uint16_t>(attempt_.transaction_id);
    }

    [[nodiscard]] FrameState test(std::span<const std::byte> received) const {
        return protocol_.frame_state(request_, attempt_, received);
    }

    DecodeResult decode(std::span<const std::byte> frame) {
        state_ = driver::DeviceState{};
        std::array<driver::DeliveredSample, 1> storage{};
        driver::SampleSink sink{storage, {}};
        return protocol_.decode(*device_, state_, request_, attempt_, frame,
                                sink);
    }

    // The device state the last decode left.
    [[nodiscard]] const driver::DeviceState& state() const { return state_; }

    // The normal answer: the first 12 bytes of the request echoed, the
    // length 6.
    [[nodiscard]] std::vector<std::byte> echo() const {
        std::vector<std::byte> frame(tx_bytes_.begin(),
                                     tx_bytes_.begin() + WRITE_ANSWER_BYTES);
        frame[5] = std::byte{6};
        return frame;
    }

    [[nodiscard]] std::vector<std::byte> exception(unsigned code) const {
        return {tx_bytes_[0],
                tx_bytes_[1],
                std::byte{0},
                std::byte{0},
                std::byte{0},
                std::byte{3},
                tx_bytes_[6],
                tx_bytes_[7] | static_cast<std::byte>(EXCEPTION_BIT),
                static_cast<std::byte>(code)};
    }

private:
    const driver::CompiledDevice* device_;
    ModbusProtocol protocol_;
    driver::ChannelState channel_;
    Request request_;
    driver::Attempt attempt_;
    driver::DeviceState state_;
    std::array<std::byte, MAX_TCP_FRAME_BYTES> tx_bytes_{};
    driver::TxBuffer tx_{.bytes = tx_bytes_};
};

const driver::CompiledDevice* device_of(const Compiled& compiled) {
    const driver::CompiledDevice* device = first_device(compiled);
    if (device == nullptr || device->outputs.empty()) {
        ADD_FAILURE() << "no output";
        return nullptr;
    }
    return device;
}

TEST(EncodeWrite, OneCoilIsFunction5WithFF00ForOnAnd0ForOff) {
    const Compiled compiled =
        compile_ok(with_outputs(point("run", "table: coil, register: 12"),
                                output("o", "single", "run")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult switched_on = exchange.send(device->outputs[0].value, 1);
    ASSERT_EQ(switched_on.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(switched_on.expected_max, WRITE_ANSWER_BYTES);
    EXPECT_EQ(exchange.sent(switched_on.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x05, 0x00, 0x0C,
                     0xFF, 0x00}));
    const EncodeResult off = exchange.send(device->outputs[0].value, 0);
    ASSERT_EQ(off.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(off.length),
              bytes({0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x01, 0x05, 0x00, 0x0C,
                     0x00, 0x00}));
}

TEST(EncodeWrite, OneCoilIsFunction15OnADeviceWithout5) {
    const Compiled compiled = compile_ok(with_outputs(
        point("run", "table: coil, register: 12"), output("o", "single", "run"),
        "        functions: [1, 15]\n"));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult switched_on = exchange.send(device->outputs[0].value, 1);
    ASSERT_EQ(switched_on.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(switched_on.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x01, 0x0F, 0x00, 0x0C,
                     0x00, 0x01, 0x01, 0x01}));
    std::vector<std::byte> echo = exchange.echo();
    echo[10] = std::byte{0x00};
    echo[11] = std::byte{0x01};
    EXPECT_EQ(exchange.decode(echo).kind, DecodeResult::Kind::WRITE_OK);
    const EncodeResult off = exchange.send(device->outputs[0].value, 0);
    ASSERT_EQ(off.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(off.length).back(), std::byte{0x00});
}

TEST(EncodeWrite, OneRegisterIsFunction6) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result = exchange.send(device->outputs[0].value, 0x1234);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(result.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x00, 0x64,
                     0x12, 0x34}));
}

TEST(EncodeWrite, OneRegisterIsFunction16OnADeviceWithout6) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp", "table: holding, register: 100"),
        output("o", "setpoint", "sp"), "        functions: [3, 16]\n"));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result = exchange.send(device->outputs[0].value, 0x1234);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(result.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x01, 0x10, 0x00, 0x64,
                     0x00, 0x01, 0x02, 0x12, 0x34}));
}

TEST(EncodeWrite, AnExplicitFunction16ForOneRegister) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp", "table: holding, register: 100, write: { function: 16 }"),
        output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result = exchange.send(device->outputs[0].value, 7);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(std::to_integer<unsigned>(exchange.sent(result.length)[7]), 16U);
}

TEST(EncodeWrite, TwoRegistersAreFunction16MostSignificantFirst) {
    const Compiled compiled = compile_ok(
        with_outputs(point("sp", "table: holding, register: 100, type: int32"),
                     output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result =
        exchange.send(device->outputs[0].value, 0x12345678);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(result.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x0B, 0x01, 0x10, 0x00, 0x64,
                     0x00, 0x02, 0x04, 0x12, 0x34, 0x56, 0x78}));
}

// The value is laid out as a read takes it (CS A.2), so that a read-back
// shows the value written.
TEST(EncodeWrite, ThePointsWordAndByteOrderApplyAtItsOwnRegisters) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp",
              "table: holding, register: 100, type: int32, word_order: "
              "little, byte_order: little"),
        output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result =
        exchange.send(device->outputs[0].value, 0x12345678);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    const std::vector<std::byte> sent = exchange.sent(result.length);
    EXPECT_EQ(std::vector<std::byte>(sent.begin() + 13, sent.end()),
              bytes({0x78, 0x56, 0x34, 0x12}));
}

TEST(EncodeWrite, AQuantityPadsWithZerosAfterTheValue) {
    const Compiled compiled = compile_ok(with_outputs(
        point("sp",
              "table: holding, register: 100, type: uint16, write: { type: "
              "int32, quantity: 3 }"),
        output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result =
        exchange.send(device->outputs[0].value, 0xFFFFFFFE);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(result.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x0D, 0x01, 0x10, 0x00, 0x64,
                     0x00, 0x03, 0x06, 0xFF, 0xFF, 0xFF, 0xFE, 0x00, 0x00}));
}

// A point with `invert: true` (CS 4.7).
std::string inverted(std::string_view name, std::string_view address) {
    return "        - { name: " + std::string(name) + ", " +
           std::string(RW_KEYS) + ", invert: true, address: { " +
           std::string(address) + " } }\n";
}

// `invert` and an explicit write encoding exclude each other (CS A.5;
// #136 c69, D-363): CF-646 for each Modbus encoding on an inverted target,
// through this protocol's own lists. Modbus fills an output's `on` or
// `off` list only from an encoding, which the framework's rule relies on:
// `values` and `on`/`off` fill both, `value` and `mask` the `on` list only.
TEST(EncodeWrite, InvertWithEachEncodingIsCf646) {
    struct Case {
        const char* what;
        std::string address;
        const char* kind;
    };
    for (const Case& each : {
             Case{"on and off",
                  "table: holding, register: 500, type: bool, write: { on: { "
                  "table: holding, register: 501, value: 1 }, off: { table: "
                  "holding, register: 502, value: 1 } }",
                  "single"},
             Case{"values",
                  "table: coil, register: 9, write: { values: { true: 0, "
                  "false: 1 } }",
                  "single"},
             Case{"value, pulse",
                  "table: coil, register: 10, write: { value: 1 }", "pulse"},
             Case{"value, trigger",
                  "table: coil, register: 11, write: { value: 1 }", "trigger"},
             Case{"mask",
                  "table: holding, register: 7, type: bool, write: { mask: "
                  "0x0010 }",
                  "single"},
         }) {
        const Compiled compiled =
            compile_modbus(with_outputs(inverted("target", each.address),
                                        output("o", each.kind, "target")));
        EXPECT_FALSE(compiled.status.ok()) << each.what;
        EXPECT_TRUE(
            has_error(compiled, "CF-646",
                      "has invert: true and an explicit write encoding"))
            << each.what;
    }
}

// A plain pulse or trigger has no `on` list and is refused for that
// (CF-641, as without `invert`), never taken for an encoding (D-363).
TEST(EncodeWrite, APlainInvertedPulseIsNoEncoding) {
    for (const char* kind : {"pulse", "trigger"}) {
        const Compiled compiled = compile_modbus(
            with_outputs(inverted("run", "table: coil, register: 9"),
                         output("o", kind, "run")));
        EXPECT_TRUE(has_error(compiled, "CF-641", "no on writes")) << kind;
        EXPECT_FALSE(has_error(compiled, "CF-646", "")) << kind;
    }
}

TEST(EncodeWrite, AMaskIsWrittenWhole) {
    const Compiled compiled = compile_ok(with_outputs(
        point("reset",
              "table: holding, register: 7, type: bool, write: { mask: "
              "0x0010 }"),
        output("o", "single", "reset")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult result = exchange.send(device->outputs[0].on);
    ASSERT_EQ(result.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(result.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x00, 0x07,
                     0x00, 0x10}));
}

// An `on` or `off` at another register than the point's is in the
// protocol's order (D-257).
TEST(EncodeWrite, AnOnRegisterIsInTheProtocolsOrder) {
    const Compiled compiled = compile_ok(with_outputs(
        point("cb",
              "table: holding, register: 500, type: bool, byte_order: "
              "little, write: { "
              "on: { table: holding, register: 501, value: 0xFF00 }, off: { "
              "table: holding, register: 502, value: 0xFF00 } }"),
        output("o", "single", "cb")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult switched_on = exchange.send(device->outputs[0].on);
    ASSERT_EQ(switched_on.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(switched_on.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x01, 0xF5,
                     0xFF, 0x00}));
    const EncodeResult off = exchange.send(device->outputs[0].off);
    ASSERT_EQ(off.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(off.length),  // the second transaction
              bytes({0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x01, 0xF6,
                     0xFF, 0x00}));
}

// The SCADA review of PR 399: an `on` or `off` at the point's own register
// takes the point's `byte_order`, as a value written there does, so that
// a read of the point shows it (D-257); one at another register does not.
TEST(EncodeWrite, AnOffAtThePointsOwnRegisterIsInThePointsOrder) {
    const Compiled compiled = compile_ok(with_outputs(
        point("cb",
              "table: holding, register: 500, type: bool, byte_order: "
              "little, write: { "
              "on: { table: holding, register: 501, value: 0x00FF }, off: { "
              "table: holding, register: 500, value: 0x00FF } }"),
        output("o", "single", "cb")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    const EncodeResult off = exchange.send(device->outputs[0].off);
    ASSERT_EQ(off.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(off.length),
              bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x01, 0xF4,
                     0xFF, 0x00}));
    const EncodeResult switched_on = exchange.send(device->outputs[0].on);
    ASSERT_EQ(switched_on.kind, EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.sent(switched_on.length),  // the second transaction
              bytes({0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x01, 0x06, 0x01, 0xF5,
                     0x00, 0xFF}));
}

TEST(EncodeWrite, AValueWiderThanTheStepIsNotSent) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteList list = device->outputs[0].value;
    list.steps[0].width = 32;  // two registers' value in a step of one
    WriteExchange exchange(*device);
    EXPECT_EQ(exchange.send(list, 1).kind, EncodeResult::Kind::REFUSED);
}

// Every prefix of `answer` needs more.
::testing::AssertionResult every_prefix_needs_more(
    const WriteExchange& exchange, std::span<const std::byte> answer) {
    for (std::size_t size = 0; size < answer.size(); ++size) {
        if (exchange.test(answer.first(size)).kind !=
            FrameState::Kind::NEED_MORE) {
            return ::testing::AssertionFailure()
                   << "a prefix of " << size << " bytes";
        }
    }
    return ::testing::AssertionSuccess();
}

TEST(DecodeWrite, TheEchoIsWriteOk) {
    const Compiled compiled = compile_ok(
        with_outputs(point("sp", "table: holding, register: 100, type: int32"),
                     output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    const std::vector<std::byte> answer = exchange.echo();
    const FrameState state = exchange.test(answer);
    EXPECT_EQ(state.kind, FrameState::Kind::COMPLETE);
    EXPECT_EQ(state.length, WRITE_ANSWER_BYTES);
    EXPECT_EQ(exchange.decode(answer).kind, DecodeResult::Kind::WRITE_OK);
    EXPECT_TRUE(every_prefix_needs_more(exchange, answer));
}

TEST(DecodeWrite, AnAnswerOfAnotherLengthOrFunctionIsBroken) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    std::vector<std::byte> longer = exchange.echo();
    longer[5] = std::byte{7};
    longer.push_back(std::byte{0});
    EXPECT_EQ(exchange.test(longer).kind, FrameState::Kind::BROKEN);
    EXPECT_EQ(exchange.decode(longer).kind, DecodeResult::Kind::BROKEN);
    std::vector<std::byte> other = exchange.echo();
    other[7] = std::byte{16};
    EXPECT_EQ(exchange.test(other).kind, FrameState::Kind::BROKEN);
    EXPECT_EQ(exchange.decode(other).kind, DecodeResult::Kind::BROKEN);
}

// One row of annex A's table, the write column.
struct ExceptionCase {
    unsigned code;
    DecodeResult::Kind kind;
    Reason reason;
};

// The exception answer of `row.code` is complete and decodes to its row,
// the code in `raw`.
::testing::AssertionResult decodes_to(WriteExchange& exchange,
                                      const ExceptionCase& row) {
    const std::vector<std::byte> answer = exchange.exception(row.code);
    if (exchange.test(answer).kind != FrameState::Kind::COMPLETE) {
        return ::testing::AssertionFailure() << row.code << " not complete";
    }
    const DecodeResult result = exchange.decode(answer);
    if (result.kind != row.kind ||
        result.reason != static_cast<std::uint16_t>(row.reason) ||
        result.raw != row.code) {
        return ::testing::AssertionFailure()
               << row.code << ": kind " << static_cast<int>(result.kind)
               << ", reason " << result.reason << ", raw " << result.raw;
    }
    return ::testing::AssertionSuccess();
}

// Annex A's table, the write column.
TEST(DecodeWrite, EachExceptionCodeIsTheOutcomeOfAnnexA) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    const auto refused = DecodeResult::Kind::REFUSED;
    for (const ExceptionCase& row : std::initializer_list<ExceptionCase>{
             {0x01, refused, Reason::NOT_SUPPORTED},
             {0x02, refused, Reason::INVALID_VALUE},
             {0x03, refused, Reason::INVALID_VALUE},
             {0x04, refused, Reason::REJECTED_MODE},
             {0x05, refused, Reason::DEVICE_FAULT},
             {0x06, DecodeResult::Kind::BUSY, Reason::NONE},
             {0x0A, DecodeResult::Kind::UNREACHABLE, Reason::NONE},
             {0x0B, DecodeResult::Kind::TARGET_SILENT, Reason::NONE},
             {0x80, refused, Reason::DEVICE_FAULT}}) {
        EXPECT_TRUE(decodes_to(exchange, row));
    }
}

// The owner's ruling (D-257, D-285): an echo of another address or value
// is ECHO_MISMATCH, with what was sent and echoed for the record.
TEST(DecodeWrite, AnEchoOfAnotherAddressOrValueIsAMismatchWithItsFields) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    std::vector<std::byte> other_address = exchange.echo();
    other_address[9] = std::byte{101};
    EXPECT_EQ(exchange.test(other_address).kind, FrameState::Kind::COMPLETE);
    EXPECT_EQ(exchange.decode(other_address).kind,
              DecodeResult::Kind::ECHO_MISMATCH);
    const driver::WriteEcho& echo = exchange.state().echo;
    EXPECT_EQ(echo.sent_address, 100U);
    EXPECT_EQ(echo.echo_address, 101U);
    EXPECT_EQ(echo.sent_value, 5U);
    EXPECT_EQ(echo.echo_value, 5U);
    EXPECT_EQ(echo.sent_quantity, 1U);
    EXPECT_EQ(echo.echo_quantity, 1U);
    std::vector<std::byte> other_value = exchange.echo();
    other_value[11] = std::byte{6};
    EXPECT_EQ(exchange.decode(other_value).kind,
              DecodeResult::Kind::ECHO_MISMATCH);
    EXPECT_EQ(exchange.state().echo.echo_value, 6U);
}

// Function 16 echoes its quantity: another is a mismatch of the units.
TEST(DecodeWrite, AnEchoOfAnotherQuantityIsAMismatch) {
    const Compiled compiled = compile_ok(
        with_outputs(point("sp", "table: holding, register: 100, type: int32"),
                     output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    std::vector<std::byte> one = exchange.echo();
    one[11] = std::byte{1};
    EXPECT_EQ(exchange.decode(one).kind, DecodeResult::Kind::ECHO_MISMATCH);
    EXPECT_EQ(exchange.state().echo.sent_quantity, 2U);
    EXPECT_EQ(exchange.state().echo.echo_quantity, 1U);
    EXPECT_EQ(exchange.state().echo.sent_value, 0U);
}

TEST(DecodeWrite, AnAnswerToAnEarlierWriteIsStale) {
    const Compiled compiled =
        compile_ok(with_outputs(point("sp", "table: holding, register: 100"),
                                output("o", "setpoint", "sp")));
    const driver::CompiledDevice* device = device_of(compiled);
    ASSERT_NE(device, nullptr);
    WriteExchange exchange(*device);
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    const std::vector<std::byte> first = exchange.echo();
    ASSERT_EQ(exchange.send(device->outputs[0].value, 5).kind,
              EncodeResult::Kind::OK);
    EXPECT_EQ(exchange.test(first).kind, FrameState::Kind::STALE);
}

}  // namespace
}  // namespace scada::drv_modbus::test
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
