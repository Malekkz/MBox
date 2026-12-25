// The Modbus driver process (issue #105, slice e-1; decision D-257):
// scada-drv-modbus --store against scada-tagd and scada-modbus-sim, with a
// store written as scada-conf writes it. Every channel type runs (#106,
// slice r-3c).

#include "driver_fixture.h"
#include "drv_modbus_fixture.h"
#include "drv_modbus_writes.h"
#include "requester.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"
#include "scada/test/scheduling.h"

#include <gtest/gtest.h>
#include <sched.h>

#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test::driver_it {
namespace {

// The driver logs each failed open of c2's port as `open failed`, and
// never that c2 is not run (D-244 ended for Modbus).
::testing::AssertionResult logs_each_failed_open_of_c2(ChildProcess& driver) {
    if (const ::testing::AssertionResult logged =
            logs(driver, R"(MESSAGE_ID="driver-connection-refused" )"
                         R"(CHANNEL="c2" REASON="open failed")");
        !logged) {
        return logged;
    }
    if (has(driver.err(), R"(MESSAGE_ID="driver-channel-not-run")")) {
        return ::testing::AssertionFailure() << driver.err();
    }
    return ::testing::AssertionSuccess();
}

// The executable runs its configuration from the store: the `tcp` channel
// reads the simulator, and the `rtu` channel, whose port is not there, is
// run and never opened: connecting, its point BAD, each failed open logged
// with the reason `open failed`, never connected. A stop ends it with exit 0.
TEST_F(ModbusProcess, ATcpChannelRunsAndASerialChannelWithoutItsPortWaits) {
    start_tagd(
        {{.name = "c1", .tags = {"d1.p"}}, {.name = "c2", .tags = {"d2.p"}}});
    const std::uint16_t port = start_modbus_sim();
    ASSERT_NE(port, 0);
    activate(
        "channels:\n" +
        channel("c1",
                "type: tcp, host: 127.0.0.1, port: " + std::to_string(port),
                "d1") +
        channel("c2", "type: rtu, device: /dev/scada-test-no-such-line", "d2"));
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(reads_the_simulator());
    EXPECT_TRUE(logs_each_failed_open_of_c2(*driver));
    // c2 runs, and waits for its port.
    EXPECT_TRUE(waits_for_its_port("c2", "d2", "d2.p"));
    EXPECT_TRUE(stops_cleanly(*driver));
}

// Every thread of `driver` under SCHED_OTHER, then a clean stop with no
// record of a kept policy (#545, D-360).
::testing::AssertionResult ends_normal(ChildProcess& driver) {
    const std::vector<std::string> off =
        threads_off_the_normal_scheduler(driver.pid());
    if (!off.empty()) {
        ::testing::AssertionResult failed = ::testing::AssertionFailure();
        for (const std::string& thread : off) {
            failed << thread << "; ";
        }
        return failed;
    }
    if (const ::testing::AssertionResult stopped = stops_cleanly(driver);
        !stopped) {
        return stopped;
    }
    if (has(driver.err(), "thread-policy-inherited")) {
        return ::testing::AssertionFailure() << driver.err();
    }
    return ::testing::AssertionSuccess();
}

// Started under SCHED_BATCH (no privilege needed; it stands for a real-time
// policy), the driver puts its main thread under the normal scheduler
// first, so no thread of it stays under the policy it was started with
// (#545, D-360). Every thread is checked; no record of a kept policy.
TEST_F(ModbusProcess, EveryThreadLeavesThePolicyTheDriverWasStartedWith) {
    start_tagd({{.name = "c1", .tags = {"d1.p"}}});
    const std::uint16_t port = start_modbus_sim();
    ASSERT_NE(port, 0);
    activate("channels:\n" + channel("c1",
                                     "type: tcp, host: 127.0.0.1, port: " +
                                         std::to_string(port),
                                     "d1"));
    // Started from this thread under SCHED_BATCH, which then leaves it.
    std::optional<ChildProcess> driver = [&] {
        const UnderPolicy batch(SCHED_BATCH);
        return batch.set() ? start_driver({"--store", store().string()})
                           : std::nullopt;
    }();
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    ASSERT_TRUE(receives(listener(), "READY=1")) << driver->err();
    observe();
    EXPECT_TRUE(reads_the_simulator());
    EXPECT_TRUE(ends_normal(*driver));
}

// The driver runs, and its start log holds no output.
::testing::AssertionResult runs_holding_nothing(ChildProcess& driver) {
    if (const ::testing::AssertionResult running =
            logs(driver, R"(MESSAGE_ID="driver-running")");
        !running) {
        return running;
    }
    if (has(driver.err(), R"(MESSAGE_ID="driver-output-held")")) {
        return ::testing::AssertionFailure() << driver.err();
    }
    return ::testing::AssertionSuccess();
}

// The operator's SELECT of `value` on `target`, answered OK with no write
// on the wire (`sim_out`, the simulator's lines), then its OPERATE,
// answered OK, after which `reads_back` holds.
::testing::AssertionResult selects_then_operates(
    Requester& requester, std::uint32_t target, std::uint64_t value,
    const std::function<std::string()>& sim_out,
    const std::function<bool()>& reads_back) {
    std::uint64_t selection = 0;
    if (::testing::AssertionResult selected = answered_ok(
            post_and_answer(requester,
                            request_of(target, SCADA_OP_SELECT, value)),
            selection);
        !selected) {
        return selected << " (SELECT)";
    }
    if (write_requests(sim_out()) != 0) {
        return ::testing::AssertionFailure() << "a write on SELECT\n"
                                             << sim_out();
    }
    scada_write_request operate = request_of(target, SCADA_OP_OPERATE, value);
    operate.select_request_id = selection;
    std::uint64_t operation = 0;
    if (::testing::AssertionResult operated =
            answered_ok(post_and_answer(requester, operate), operation);
        !operated) {
        return operated << " (OPERATE)";
    }
    if (!reads_back()) {
        return ::testing::AssertionFailure() << "not read back";
    }
    return ::testing::AssertionSuccess();
}

// The value the test writes to d1.level.
constexpr std::uint64_t LEVEL = 77;

// d1.level holds LEVEL, GOOD.
bool holds_the_level_written(const scada_value& value) {
    return good_with(value, LEVEL);
}

// The write slice (D-257): a Modbus output is not held by the protocol. The
// operator's SELECT of the sbo setpoint out1 is answered OK with nothing
// sent; its OPERATE is answered OK, the simulator receives one write of
// holding register 2, and d1.level reads the value written.
TEST_F(ModbusProcess, ASelectAndOperateOfAModbusOutputIsWrittenOnTheWire) {
    std::unique_ptr<Requester> requester = prepare_held_tree();
    ASSERT_NE(requester, nullptr);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(runs_holding_nothing(*driver));
    observe();
    EXPECT_TRUE(reads_the_simulator());
    EXPECT_TRUE(selects_then_operates(
        *requester, requester->handle("d1.level"), LEVEL,
        [this] { return sim_out(); },
        [this] {
            return eventually(handle("d1.level"), holds_the_level_written);
        }));
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(wrote_once(sim_out(), sim("writes gw 1 holding 2")));
}

// The OPERATE of `value` on `target` after its SELECT, answered OK; the
// OPERATE's result, or nothing (with a failure) when the SELECT failed.
std::optional<scada_write_result> operate_selected(Requester& requester,
                                                   std::uint32_t target,
                                                   std::uint64_t value) {
    std::uint64_t selection = 0;
    if (const ::testing::AssertionResult selected = answered_ok(
            post_and_answer(requester,
                            request_of(target, SCADA_OP_SELECT, value)),
            selection);
        !selected) {
        ADD_FAILURE() << selected.message() << " (SELECT)";
        return std::nullopt;
    }
    scada_write_request operate = request_of(target, SCADA_OP_OPERATE, value);
    operate.select_request_id = selection;
    return post_and_answer(requester, operate);
}

// `result` is TIMEOUT NO_RESPONSE, and the driver logged the echo mismatch
// of a write of LEVEL to holding register 2 echoed as register 3, and,
// unless `on_a_line`, closed the connection for a broken answer: a line has
// none to close, it keeps its quiet time (DI 7.2).
::testing::AssertionResult no_response_and_logged(
    const std::optional<scada_write_result>& result, ChildProcess& driver,
    bool on_a_line = false) {
    if (const ::testing::AssertionResult timed_out = no_response(result);
        !timed_out) {
        return timed_out;
    }
    if (const ::testing::AssertionResult logged = logs(
            driver, R"(MESSAGE_ID="driver-write-echo-mismatch" CHANNEL="c1" )"
                    R"(DEVICE="d1" SENT="address 2 value 77 quantity 1" )"
                    R"(ECHO="address 3 value 77 quantity 1" COUNT="1")");
        !logged) {
        return logged;
    }
    if (on_a_line) {
        if (has(driver.err(), R"(MESSAGE_ID="driver-connection-closed")")) {
            return ::testing::AssertionFailure() << driver.err();
        }
        return ::testing::AssertionSuccess();
    }
    return logs(driver, R"(MESSAGE_ID="driver-connection-closed" )"
                        R"(CHANNEL="c1" REASON="broken answer")");
}

// The owner's ruling on an echo that does not match (D-257, D-285): the
// simulator applies the write and echoes another address. The OPERATE is
// TIMEOUT NO_RESPONSE, the mismatch is logged with what was sent and
// echoed, the connection is closed, and the write is never sent again.
TEST_F(ModbusProcess, AWriteEchoOfAnotherAddressIsNoResponseAndLogged) {
    std::unique_ptr<Requester> requester = prepare_held_tree();
    ASSERT_NE(requester, nullptr);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(reads_the_simulator());
    ASSERT_EQ(sim("fault gw 1 echo_address function 6"), "ok");
    EXPECT_TRUE(no_response_and_logged(
        operate_selected(*requester, requester->handle("d1.level"), LEVEL),
        *driver));
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(wrote_once(sim_out(), sim("writes gw 1 holding 2")));
}

// The SELECT of `value` on `target` answered OK, then its OPERATE posted
// without waiting for its result.
::testing::AssertionResult operate_posted(Requester& requester,
                                          std::uint32_t target,
                                          std::uint64_t value) {
    std::uint64_t selection = 0;
    if (::testing::AssertionResult selected = answered_ok(
            post_and_answer(requester,
                            request_of(target, SCADA_OP_SELECT, value)),
            selection);
        !selected) {
        return selected << " (SELECT)";
    }
    scada_write_request operate = request_of(target, SCADA_OP_OPERATE, value);
    operate.select_request_id = selection;
    if (const int posted = requester.post(0, operate); posted != SCADA_OK) {
        return ::testing::AssertionFailure() << "OPERATE refused: " << posted;
    }
    return ::testing::AssertionSuccess();
}

// The installed stop time (`TimeoutStopSec`, D-257): an orderly stop with a
// write in flight ends within it.
constexpr std::chrono::seconds STOP_TIME{65};

// How long a look at the result queue waits: one slice of the requester.
constexpr std::chrono::milliseconds A_LOOK{1};

// SIGTERM to `driver` while the OPERATE of `requester` (source 0) waits
// for its answer, proved by order, not by time (the systems review of PR
// 399): the driver's stop record is on its standard error before the
// result is posted. A result already there means the stop came after the
// answer (a stall longer than the simulator's delay), and fails.
::testing::AssertionResult stopping_before_the_result(ChildProcess& driver,
                                                      Requester& requester) {
    static_cast<void>(driver.send_signal(SIGTERM));
    if (const ::testing::AssertionResult stopping =
            logs(driver, R"(MESSAGE_ID="driver-stopping")");
        !stopping) {
        return stopping;
    }
    if (requester.result(0, A_LOOK).has_value()) {
        return ::testing::AssertionFailure()
               << "the OPERATE was answered before the driver's stop record";
    }
    return ::testing::AssertionSuccess();
}

// The clean exit of `driver` within STOP_TIME of `stopping`.
::testing::AssertionResult ended_within_the_stop_time(
    ChildProcess& driver, std::chrono::steady_clock::time_point stopping) {
    const std::optional<ChildEnding> ending = driver.wait_for_ending(STOP_TIME);
    if (!ending.has_value()) {
        return ::testing::AssertionFailure()
               << "not ended within the stop time: " << driver.err();
    }
    if (ending->by_signal || ending->number != 0) {
        return ::testing::AssertionFailure()
               << "no clean exit: " << driver.err();
    }
    const auto took = std::chrono::steady_clock::now() - stopping;
    if (took >= STOP_TIME) {
        return ::testing::AssertionFailure()
               << "the stop took "
               << std::chrono::duration_cast<std::chrono::milliseconds>(took)
                      .count()
               << " ms";
    }
    return ::testing::AssertionSuccess();
}

// The stop of `driver` with the OPERATE of `requester` waiting for its
// answer, and its clean exit within the stop time.
::testing::AssertionResult stops_with_the_write_pending(ChildProcess& driver,
                                                        Requester& requester) {
    const auto stopping = std::chrono::steady_clock::now();
    if (const ::testing::AssertionResult overlap =
            stopping_before_the_result(driver, requester);
        !overlap) {
        return overlap;
    }
    return ended_within_the_stop_time(driver, stopping);
}

// The OPERATE of d1.level to LEVEL posted by `requester` once `delayed`
// (the simulator's delay fault) holds, and its write seen on the wire
// (`write_seen`).
::testing::AssertionResult a_write_in_flight(
    Requester& requester, const std::function<bool()>& delayed,
    const std::function<bool()>& write_seen) {
    if (!delayed()) {
        return ::testing::AssertionFailure() << "no delay fault";
    }
    if (const ::testing::AssertionResult posted =
            operate_posted(requester, requester.handle("d1.level"), LEVEL);
        !posted) {
        return posted;
    }
    if (!write_seen()) {
        return ::testing::AssertionFailure() << "no write on the wire";
    }
    return ::testing::AssertionSuccess();
}

// The systems review of PR 399 (D-257, D-286): a stop that arrives while a
// write is in flight completes it. The simulator answers function 6 2.5 s
// late (within d1's `write_timeout` of 5 s); once it has the write, the
// driver is stopped. Its stop record comes before the OPERATE's result
// (the overlap, by order), it ends cleanly within the stop time, the
// OPERATE is answered OK, and the write was applied once.
TEST_F(ModbusProcess, AStopWithAWriteInFlightCompletesTheWrite) {
    std::unique_ptr<Requester> requester =
        prepare_held_tree("        write_timeout: 5s\n");
    ASSERT_NE(requester, nullptr);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    observe();
    EXPECT_TRUE(reads_the_simulator());
    ASSERT_TRUE(a_write_in_flight(
        *requester,
        [this] { return sim("fault gw 1 delay 2500 function 6") == "ok"; },
        [this] {
            return sim_says([](std::string_view out) {
                return write_requests(std::string(out)) == 1U;
            });
        }))
        << sim_out();
    EXPECT_TRUE(stops_with_the_write_pending(*driver, *requester));
    std::uint64_t operation = 0;
    EXPECT_TRUE(answered_ok(requester->result(0), operation));
    EXPECT_TRUE(wrote_once(sim_out(), sim("writes gw 1 holding 2")));
}

// The operator's SELECT of `target`, and an OPERATE of it, each refused
// REJECTED NOT_SUPPORTED.
::testing::AssertionResult select_and_operate_refused(Requester& requester,
                                                      std::uint32_t target) {
    scada_write_request request = request_of(target, SCADA_OP_SELECT, LEVEL);
    if (::testing::AssertionResult selected =
            rejected_not_supported(post_and_answer(requester, request));
        !selected) {
        return selected << " (SELECT)";
    }
    request.operation = SCADA_OP_OPERATE;
    request.select_request_id = 1;
    if (::testing::AssertionResult operated =
            rejected_not_supported(post_and_answer(requester, request));
        !operated) {
        return operated << " (OPERATE)";
    }
    return ::testing::AssertionSuccess();
}

// SCADA note A on PR 399 (R-22, DI 8.2 check 3 and 8.13; D-257): with the
// protocol's hold lifted, a Modbus output whose fail-safe action cannot be
// carried out yet is still refused by the driver, and the device is never
// asked. out1 has `on_shutdown: safe`: the start log names it under R-22,
// its SELECT and OPERATE are refused REJECTED NOT_SUPPORTED, and once the
// driver has stopped (no write can follow) the simulator saw no write.
TEST_F(ModbusProcess, AnOutputHeldByR22IsRefusedAndNothingIsWritten) {
    std::unique_ptr<Requester> requester =
        prepare_held_tree({}, ", on_shutdown: safe");
    ASSERT_NE(requester, nullptr);
    std::optional<ChildProcess> driver =
        start_driver({"--store", store().string()});
    if (!driver.has_value()) {
        FAIL() << "no driver";
    }
    EXPECT_TRUE(logs(*driver,
                     R"(MESSAGE_ID="driver-output-held" OUTPUT="out1" )"
                     R"(TARGET="d1.level" RULE="on_shutdown" )"
                     R"(ACTION="on_shutdown: safe")"));
    observe();
    EXPECT_TRUE(reads_the_simulator());
    EXPECT_TRUE(
        select_and_operate_refused(*requester, requester->handle("d1.level")));
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(wrote_nothing(sim_out(), sim("writes gw 1 holding 2")));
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

// In driver log `err`, the lines c1 and c2 on `ptys`: each port's
// `driver-serial-rs485` once and a `driver-connection-kept`, or, when
// `reopened`, twice (one per generation) and kept never.
::testing::AssertionResult each_line_opened(
    const std::string& err, const std::vector<std::string>& ptys,
    bool reopened) {
    for (std::size_t line = 0; line < ptys.size(); ++line) {
        const std::string channel = "c" + std::to_string(line + 1);
        const std::size_t opens =
            count_of(err, R"(MESSAGE_ID="driver-serial-rs485" CHANNEL=")" +
                              channel + R"(" PORT=")" + ptys[line] + "\"");
        const std::size_t kept =
            count_of(err, R"(MESSAGE_ID="driver-connection-kept" CHANNEL=")" +
                              channel + "\"");
        if (opens != (reopened ? 2U : 1U) || kept != (reopened ? 0U : 1U)) {
            return ::testing::AssertionFailure()
                   << channel << ": " << opens << " opens, " << kept
                   << " kept, in: " << err;
        }
    }
    return ::testing::AssertionSuccess();
}

}  // namespace

// The generation change of a tree of several channels (DI 9.2; #324, fixed
// by PR 327, D-260): scada-tagd starts again on a changed tag set, a new
// generation, with a new version made active first, as an apply does. The
// driver changes over, both channels read again under the new version, and
// a stop ends it with exit 0; before #324's fix the driver aborted on a
// second producer of a log queue. No connect or open is refused meanwhile:
// on a line (r-4) the old generation's engine must release each port,
// opened exclusively (7.2), before the new one opens it, or the new one
// meets EBUSY and its line stays dark until the back-off. With
// `next_line`, the new version gives the lines another rate (a reset key,
// D-214): each port is closed by the old generation and opened again by
// the new one; without, each connection is kept across the change.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusProcess::generation_change_of_two_channels(
    const std::optional<std::string>& next_line) {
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
    if (next_line.has_value()) {
        use_rtu(*next_line);
    }
    activate(two_channel_tree(ports), {}, 2, CONFIG_ID_2);
    restart_tagd();
    EXPECT_TRUE(logs(*driver, R"(MESSAGE_ID="driver-generation-changed")"));
    observe();
    EXPECT_TRUE(both_read_under(CONFIG_ID_2_TAG)) << driver->err();
    EXPECT_TRUE(stops_cleanly(*driver));
    // The stop flushed every record: none of a refused connect or open
    // (BUSY on a line), in either generation.
    EXPECT_EQ(
        count_of(driver->err(), R"(MESSAGE_ID="driver-connection-refused")"),
        0U)
        << driver->err();
    if (channel_type() == "rtu") {
        // On a line: each port opened once and kept, or opened again by the
        // new generation (each generation's worker logs its first open).
        EXPECT_TRUE(each_line_opened(driver->err(), {pty_path(1), pty_path(2)},
                                     next_line.has_value()));
    }
}

namespace {

TEST_F(ModbusProcess, AGenerationChangeOfTwoChannelsRunsTheNewGeneration) {
    generation_change_of_two_channels();
}

// --- The echo check in RTU framing (#106, r-4) -----------------------------

// The write echo test of ModbusProcess in the fixture's framing: the
// simulator applies the write and echoes another address; the OPERATE is
// TIMEOUT NO_RESPONSE, the mismatch logged, and the write never sent again.
// RTU's echo check is what keeps a late answer of an abandoned write from
// being taken for another's (annex A, D-285).
class ModbusRtuOverTcpProcess : public ModbusProcess {
protected:
    ModbusRtuOverTcpProcess() { use_rtu_over_tcp(); }

    // `driver` stops cleanly, and on a line its whole log, flushed by the
    // stop, has no `driver-connection-closed`.
    ::testing::AssertionResult stops_having_closed_nothing_on_a_line(
        ChildProcess& driver) {
        if (const ::testing::AssertionResult stopped = stops_cleanly(driver);
            !stopped) {
            return stopped;
        }
        if (channel_type() == "rtu" &&
            count_of(driver.err(),
                     R"(MESSAGE_ID="driver-connection-closed")") != 0) {
            return ::testing::AssertionFailure() << driver.err();
        }
        return ::testing::AssertionSuccess();
    }

    void write_echo_of_another_address() {
        std::unique_ptr<Requester> requester = prepare_held_tree();
        ASSERT_NE(requester, nullptr);
        std::optional<ChildProcess> driver =
            start_driver({"--store", store().string()});
        if (!driver.has_value()) {
            FAIL() << "no driver";
        }
        observe();
        EXPECT_TRUE(reads_the_simulator());
        ASSERT_EQ(sim("fault gw 1 echo_address function 6"), "ok");
        EXPECT_TRUE(no_response_and_logged(
            operate_selected(*requester, requester->handle("d1.level"), LEVEL),
            *driver, channel_type() == "rtu"));
        // On a line nothing is closed, over the whole run: the stop
        // flushed every record.
        EXPECT_TRUE(stops_having_closed_nothing_on_a_line(*driver));
        EXPECT_TRUE(wrote_once(sim_out(), sim("writes gw 1 holding 2")));
    }
};

// Over `rtu_over_tcp`: the broken answer closes the connection, as on
// `tcp`.
TEST_F(ModbusRtuOverTcpProcess,
       AWriteEchoOfAnotherAddressIsNoResponseAndLogged) {
    write_echo_of_another_address();
}

class ModbusRtuProcess : public ModbusRtuOverTcpProcess {
protected:
    ModbusRtuProcess() { use_rtu(); }
};

// On a line: nothing is closed; the line keeps its quiet time.
TEST_F(ModbusRtuProcess, AWriteEchoOfAnotherAddressIsNoResponseAndLogged) {
    write_echo_of_another_address();
}

// Test 30 on two lines (r-4): each port is kept across the generation
// change, opened once, and both lines read under the new version.
TEST_F(ModbusRtuProcess, AGenerationChangeOfTwoChannelsRunsTheNewGeneration) {
    generation_change_of_two_channels();
}

// The same with the lines' rate changed: each port, opened exclusively, is
// closed by the old generation before the new one opens it again; no
// BUSY, and both lines read under the new version.
TEST_F(ModbusRtuProcess, AGenerationChangeThatReopensThePortsMeetsNoBusyPort) {
    generation_change_of_two_channels(
        "baud: 57600, parity: none, stop_bits: 1");
}

}  // namespace
}  // namespace scada::test::driver_it
