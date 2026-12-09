// The Modbus driver process (issue #105, slice e-1; decision D-257):
// scada-drv-modbus --store against scada-tagd and scada-modbus-sim, with a
// store written as scada-conf writes it. A `tcp` channel runs; an
// `rtu_over_tcp` channel is bound but not run until #106 (D-244).

#include "driver_fixture.h"
#include "drv_modbus_fixture.h"
#include "requester.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test::driver_it {
namespace {

// The executable runs its configuration from the store: the `tcp` channel
// reads the simulator, and the `rtu_over_tcp` channel is disabled with the
// protocol's reason (D-244): BAD with NOT_INIT, never connected, one
// WARNING record at the start. A stop ends it with exit 0.
TEST_F(ModbusProcess, ATcpChannelRunsAndAnRtuChannelIsNotRun) {
    start_tagd(
        {{.name = "c1", .tags = {"d1.p"}}, {.name = "c2", .tags = {"d2.p"}}});
    const std::uint16_t port = start_modbus_sim();
    ASSERT_NE(port, 0);
    const LocalPort unused(false);  // nothing listens: it must not connect
    activate(
        "channels:\n" +
        channel("c1",
                "type: tcp, host: 127.0.0.1, port: " + std::to_string(port),
                "d1") +
        channel("c2",
                "type: rtu_over_tcp, host: 127.0.0.1, port: " +
                    std::to_string(unused.port()),
                "d2"));
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(runs_c1_and_not_c2()) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(has(driver->err(),
                    R"(MESSAGE_ID="driver-channel-not-run" CHANNEL="c2" )"
                    R"(REASON="RTU framing is not supported by this build )"
                    R"(until #106")"))
        << driver->err();
}

// The SELECT of `value` on `target` by an operator, or with `operation`.
scada_write_request request_of(std::uint32_t target, std::uint8_t operation,
                               std::uint64_t value) {
    scada_write_request request{};
    request.target_handle = target;
    request.operation = operation;
    request.source = SCADA_SOURCE_OPERATOR;
    request.value_type = SCADA_TYPE_INT64;
    request.value = value;
    request.user_id = 1;
    return request;
}

// Posts `request` and returns its result. The requester attached before
// the driver: until its library sees the driver's process up (TD 8.4), a
// post is PEER_DOWN and nothing is queued.
std::optional<scada_write_result> post_and_answer(
    Requester& requester, const scada_write_request& request) {
    constexpr std::chrono::milliseconds RESULT_WAIT{50};
    int posted = requester.post(0, request);
    const auto until = std::chrono::steady_clock::now() + WAIT_LIMIT;
    while (posted == SCADA_E_PEER_DOWN &&
           std::chrono::steady_clock::now() < until) {
        (void)requester.result(0, RESULT_WAIT);
        posted = requester.post(0, request);
    }
    if (posted != SCADA_OK) {
        ADD_FAILURE() << "post refused: " << posted;
        return std::nullopt;
    }
    return requester.result(0);
}

::testing::AssertionResult rejected_not_supported(
    const std::optional<scada_write_result>& result) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != SCADA_RESULT_REJECTED ||
        result->protocol_error != NOT_SUPPORTED) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// The Modbus write functions: write single coil, single register, multiple
// coils, multiple registers.
constexpr std::array<int, 4> WRITE_FUNCTIONS{5, 6, 15, 16};

// Requests of a Modbus write function the simulator read.
std::size_t write_requests(const std::string& out) {
    std::size_t count = 0;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        std::string client;
        std::string unit;
        int function = 0;
        if (words >> kind >> time >> name >> client >> unit >> function &&
            kind == "request" &&
            std::ranges::find(WRITE_FUNCTIONS, function) !=
                WRITE_FUNCTIONS.end()) {
            ++count;
        }
    }
    return count;
}

// Every Modbus output is held until #105's write slice (D-257, D-258): the
// start log lists it with the protocol's reason, a SELECT and an AUTO
// DIRECT are refused REJECTED NOT_SUPPORTED at check 3, and nothing is
// written.
// The driver runs, and its start log names out1 held by the protocol, with
// the reason.
::testing::AssertionResult logs_out1_held(ChildProcess& driver) {
    if (const ::testing::AssertionResult running =
            logs(driver, R"(MESSAGE_ID="driver-running")");
        !running) {
        return running;
    }
    const std::string reason =
        "REASON=\"" + std::string(scada::drv_modbus::HELD_UNTIL_WRITES.text()) +
        "\"";
    if (!has(driver.err(), R"(MESSAGE_ID="driver-output-held" OUTPUT="out1" )"
                           R"(TARGET="d1.level" RULE="protocol")") ||
        !has(driver.err(), reason)) {
        return ::testing::AssertionFailure() << driver.err();
    }
    return ::testing::AssertionSuccess();
}

// An operator's SELECT of the sbo output out1, and an AUTO DIRECT, which an
// sbo output takes too: both reach the hold of check 3 and are refused
// REJECTED NOT_SUPPORTED.
::testing::AssertionResult refuses_select_and_direct(Requester& requester) {
    constexpr std::uint64_t ANY_VALUE = 5;
    const std::uint32_t level = requester.handle("d1.level");
    if (::testing::AssertionResult select =
            rejected_not_supported(post_and_answer(
                requester, request_of(level, SCADA_OP_SELECT, ANY_VALUE)));
        !select) {
        return select << " (SELECT)";
    }
    scada_write_request automatic =
        request_of(level, SCADA_OP_DIRECT, ANY_VALUE);
    automatic.source = SCADA_SOURCE_AUTO;
    automatic.user_id = 0;
    return rejected_not_supported(post_and_answer(requester, automatic))
           << " (AUTO DIRECT)";
}

TEST_F(ModbusProcess, ACommandToAModbusOutputIsRefusedUntilTheWriteSlice) {
    std::unique_ptr<Requester> requester = prepare_held_tree();
    ASSERT_NE(requester, nullptr);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(logs_out1_held(*driver));
    observe();
    EXPECT_TRUE(reads_the_simulator()) << driver->err();
    EXPECT_TRUE(refuses_select_and_direct(*requester));
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// Channels c1 and c2, tcp at `ports` (two), each with device d<n> of unit 1
// and its point p on holding register 1.
std::string two_channel_tree(const std::vector<std::uint16_t>& ports) {
    return "channels:\n" +
           channel("c1",
                   "type: tcp, host: 127.0.0.1, port: " +
                       std::to_string(ports.at(0)),
                   "d1") +
           channel("c2",
                   "type: tcp, host: 127.0.0.1, port: " +
                       std::to_string(ports.at(1)),
                   "d2");
}

// The generation change of a tree of several channels (DI 9.2; #324, fixed
// by PR 327, D-260): scada-tagd starts again on a changed tag set, a new
// generation, with a new version made active first, as an apply does. The
// driver changes over, both channels read again under the new version, and
// a stop ends it with exit 0; before #324's fix the driver aborted on a
// second producer of a log queue.
TEST_F(ModbusProcess, AGenerationChangeOfTwoChannelsRunsTheNewGeneration) {
    const std::vector<ChannelTags> channels{{.name = "c1", .tags = {"d1.p"}},
                                            {.name = "c2", .tags = {"d2.p"}}};
    start_tagd(channels);
    const std::vector<std::uint16_t> ports = start_listeners({"gw1", "gw2"});
    ASSERT_EQ(ports.size(), 2U);
    activate(two_channel_tree(ports));
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    // The start ends with `driver-running`: the workers publish before it,
    // and a generation that retires before it is the start's own retire
    // path (`driver-start-retired`), not a generation change.
    ASSERT_TRUE(logs(*driver, R"(MESSAGE_ID="driver-running")"));
    observe();
    EXPECT_TRUE(both_read_under(CONFIG_ID_TAG)) << driver->err();
    // Generation 2: one tag more, so another `config_hash`.
    add_process_tag("drv-modbus.more");
    prepare_tag_set(channels);
    activate(two_channel_tree(ports), {}, 2, CONFIG_ID_2);
    restart_tagd();
    EXPECT_TRUE(logs(*driver, R"(MESSAGE_ID="driver-generation-changed")"));
    observe();
    EXPECT_TRUE(both_read_under(CONFIG_ID_2_TAG)) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
}

}  // namespace
}  // namespace scada::test::driver_it
