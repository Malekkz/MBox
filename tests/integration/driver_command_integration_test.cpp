// Write requests through a running driver, its tag database and the
// simulator (driver interface contract 2.4, 8.1, 8.2, 8.8; decisions D-150,
// D-151, D-181): the command thread takes each request from `cmd.test.cmd`,
// checks it, has the worker execute it and answers in `result.test.cmd`.
// The simulator prints a `write N` line for each write that reaches it, and
// every test counts them exactly. Review by a person: command handling.

#include "driver_fixture.h"
#include "requester.h"

#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <csignal>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGUSR1 is POSIX's, declared here
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

constexpr std::int64_t RUNNING = 3;
constexpr std::int64_t AUTO = 1;
constexpr std::int64_t MANUAL = 2;
constexpr int REASON_SHIFT = 16;
constexpr std::int32_t UNKNOWN_TARGET = 10 << REASON_SHIFT;
constexpr std::int32_t WRONG_CONTROL_MODEL = 11 << REASON_SHIFT;
constexpr std::int32_t INVALID_VALUE = 12 << REASON_SHIFT;
constexpr std::int32_t BUSY = 19 << REASON_SHIFT;
constexpr std::int32_t NOT_STARTED = 60 << REASON_SHIFT;
constexpr std::int32_t NO_RESPONSE = 40 << REASON_SHIFT;
constexpr std::int32_t COMM_FAIL = 25 << REASON_SHIFT;
constexpr std::int32_t LOCAL_AUTHORITY = 70 << REASON_SHIFT;
constexpr std::uint32_t RESULTS = 1024;  // a result queue's records

// d1 on unit 1 with its point `v`, the target of the setpoint `out1`
// (at most 100), whose mode tag `out1.mode` and the panel input
// `area.panel` are the requester's.
class Commands : public DriverProcess {
protected:
    struct Running {
        ChildProcess sim;
        ChildProcess driver;
        std::unique_ptr<Requester> requester;
    };

    std::optional<Running> run(
        const std::vector<std::string>& output_extra,
        const std::vector<std::string>& channel_extra = {},
        std::uint32_t result_capacity = RESULTS,
        const std::string& connect_ms = "1000",
        const std::vector<std::string>& sim_extra = {},
        const std::vector<std::string>& device_extra = {}) {
        with_requester(
            {.sources = {"cmd"},
             .tags = {{"out1.mode", "int64"}, {"area.panel", "bool"}},
             .result_capacity = result_capacity});
        start_tagd({{.name = "line1", .tags = {"d1.v"}}});
        // Before the driver, as `scada-cmd` runs before it: a tag of a
        // process not attached yet reads as missing until the driver looks
        // for its region again, about a second later (TD 8.4), and check 5
        // fails closed meanwhile.
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"});
        if (requester == nullptr ||
            !requester->write_int("out1.mode", MANUAL) ||
            !requester->write_bool("area.panel", false)) {
            ADD_FAILURE() << "no requester";
            return std::nullopt;
        }
        std::optional<ChildProcess> sim = start_sim(joined(
            std::vector<std::string>{"--set", "1", "0", "0", "5"}, sim_extra));
        if (!sim.has_value()) {
            return std::nullopt;
        }
        std::vector<std::string> args{"--source", "cmd"};
        args = joined(args, tcp_channel("line1", port_of(*sim), connect_ms),
                      channel_extra, device("d1", 1, "0"), device_extra,
                      std::vector<std::string>{"--output", "out1", "setpoint",
                                               "--max", "100"},
                      output_extra);
        std::optional<ChildProcess> driver = start_driver(args);
        if (!driver.has_value()) {
            return std::nullopt;
        }
        observe();
        if (!logs(*driver, R"(MESSAGE_ID="driver-commands-running")")) {
            ADD_FAILURE() << "no command thread: " << driver->err();
            return std::nullopt;
        }
        // Check 8 takes writes only from a running device.
        if (!eventually(
                handle("sys.dev.d1.state"), [](const scada_value& value) {
                    return std::bit_cast<std::int64_t>(value.value) == RUNNING;
                })) {
            ADD_FAILURE() << "the device did not run: " << driver->err();
            return std::nullopt;
        }
        return Running{.sim = std::move(*sim),
                       .driver = std::move(*driver),
                       .requester = std::move(requester)};
    }

    // An operator's DIRECT of `value` to `target`.
    static scada_write_request direct(
        std::uint32_t target, std::int64_t value,
        std::uint8_t source = SCADA_SOURCE_OPERATOR) {
        scada_write_request request{};
        request.target_handle = target;
        request.operation = SCADA_OP_DIRECT;
        request.source = source;
        request.value_type = SCADA_TYPE_INT64;
        request.value = std::bit_cast<std::uint64_t>(value);
        request.user_id = source == SCADA_SOURCE_OPERATOR ? 1 : 0;
        return request;
    }

    // Takes `count` results: how many were BUSY, and how many were
    // executed, OK. Anything else counts in neither.
    static std::pair<std::size_t, std::size_t> count_busy(Requester& requester,
                                                          std::size_t count) {
        std::size_t busy = 0;
        std::size_t executed = 0;
        for (std::size_t request = 0; request < count; ++request) {
            const scada_write_result result =
                requester.result(0).value_or(scada_write_result{});
            busy += result.status == SCADA_RESULT_REJECTED &&
                            result.protocol_error == BUSY
                        ? 1
                        : 0;
            executed += result.status == SCADA_RESULT_OK ? 1 : 0;
        }
        return {busy, executed};
    }

    // The `write N` lines the simulator printed, the writes that reached
    // the device, once its output holds at least `expected` of them (or
    // the wait's limit passed): each is printed before its answer, so a
    // write whose result came is in it.
    static std::size_t writes(ChildProcess& sim, std::size_t expected) {
        (void)sim.wait_for_output(
            [expected](std::string_view out) {
                return count_of(out, "write ") >= expected;
            },
            WAIT_LIMIT);
        return count_of(sim.out(), "write ");
    }

    // True once the simulator's output holds `text`, within `limit`.
    static bool says(ChildProcess& sim, std::string_view text,
                     std::chrono::milliseconds limit = WAIT_LIMIT) {
        return sim.wait_for_output(
            [text](std::string_view out) {
                return out.find(text) != std::string_view::npos;
            },
            limit);
    }

    // SIGTERM, and the driver's record that its stop began.
    static ::testing::AssertionResult stopping(ChildProcess& driver) {
        if (!driver.send_signal(SIGTERM)) {
            return ::testing::AssertionFailure() << "no signal sent";
        }
        if (!logs(driver, R"(MESSAGE_ID="driver-stopping")")) {
            return ::testing::AssertionFailure() << driver.err();
        }
        return ::testing::AssertionSuccess();
    }

    // The simulator wrote the answer it held before the driver's orderly
    // close of the connection.
    static ::testing::AssertionResult answered_before_close(
        const std::string& out) {
        const std::size_t answer = out.find("answer ", out.find("held 1"));
        const std::size_t closed = out.find("peer closed");
        if (answer == std::string::npos || closed == std::string::npos ||
            answer > closed) {
            return ::testing::AssertionFailure() << out;
        }
        return ::testing::AssertionSuccess();
    }

    // The stop during held writes (D-181): the first write is held; the
    // driver is stopped; with `kept`, no close comes within 500 ms (the
    // write is not abandoned); then each of the `writes` held answers is
    // released in turn, the next write held after each but the last, and
    // the driver exits 0 after an orderly close.
    static ::testing::AssertionResult stopped_while_held(Running& running,
                                                         std::size_t count,
                                                         bool kept) {
        constexpr std::chrono::milliseconds KEPT{500};
        ChildProcess& sim = running.sim;
        if (!says(sim, "held 1")) {
            return ::testing::AssertionFailure()
                   << "no held write: " << sim.out();
        }
        if (const ::testing::AssertionResult stopped = stopping(running.driver);
            !stopped) {
            return stopped;
        }
        if (kept && says(sim, "peer ", KEPT)) {
            return ::testing::AssertionFailure()
                   << "the write was abandoned: " << sim.out();
        }
        for (std::size_t released = 1; released <= count; ++released) {
            const std::string next = "held " + std::to_string(released + 1);
            if (!sim.send_signal(SIGUSR1) ||
                (released < count && !says(sim, next))) {
                return ::testing::AssertionFailure()
                       << "no " << next << ": " << sim.out();
            }
        }
        if (const ::testing::AssertionResult ended =
                ends_with(running.driver, 0);
            !ended) {
            return ended;
        }
        if (!says(sim, "peer closed")) {
            return ::testing::AssertionFailure() << "no close: " << sim.out();
        }
        return ::testing::AssertionSuccess();
    }

    // The next result is OK and nothing follows it: the driver has ended,
    // so anything more would be in the queue already.
    static ::testing::AssertionResult only_ok(Requester& requester) {
        constexpr std::chrono::milliseconds LOOK{100};
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value()) {
            return ::testing::AssertionFailure() << "no result";
        }
        if (result->status != SCADA_RESULT_OK) {
            return ::testing::AssertionFailure()
                   << "status " << int{result->status};
        }
        if (requester.result(0, LOOK).has_value()) {
            return ::testing::AssertionFailure() << "a result more";
        }
        return ::testing::AssertionSuccess();
    }

    // Posts `request` and takes its result; true when it is `status` with
    // `error`.
    static ::testing::AssertionResult answered(
        Requester& requester, const scada_write_request& request,
        std::uint8_t status, std::int32_t error) {
        if (const int code = requester.post(0, request); code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value()) {
            return ::testing::AssertionFailure() << "no result";
        }
        if (result->status == status && result->protocol_error == error) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    // A channel that hangs after EXCHANGES exchanges (`--hang-after`),
    // with room for HELD orders, its device read RUNNING before.
    static constexpr std::size_t HELD = 3;
    static constexpr std::size_t EXCHANGES = 3;
    static std::vector<std::string> hangs_holding() {
        return {"--hang-after", std::to_string(EXCHANGES),
                "--max-pending-writes", std::to_string(HELD)};
    }

    // Once the simulator has seen the request whose answer the worker
    // waits for in vain, the worker is past its last boundary and takes
    // no order. HELD + 1 requests in one wake then leave HELD in flight,
    // and the last, BUSY at once, says the others were taken. The BUSY
    // request's id (the library's); nothing if anything went otherwise.
    static std::optional<std::uint64_t> hold_orders(Running& running,
                                                    std::uint32_t target) {
        const bool hung = running.sim.wait_for_output(
            [](std::string_view out) {
                return count_of(out, "request ") == EXCHANGES + 1;
            },
            WAIT_LIMIT);
        if (!hung) {
            ADD_FAILURE() << "no hung request: " << running.sim.out();
            return std::nullopt;
        }
        Requester& requester = *running.requester;
        if (const int code = requester.post_all(
                0,
                std::vector<scada_write_request>(HELD + 1, direct(target, 5)));
            code != SCADA_OK) {
            ADD_FAILURE() << "post refused: " << code;
            return std::nullopt;
        }
        const std::optional<scada_write_result> busy = requester.result(0);
        if (!busy.has_value() || busy->protocol_error != BUSY) {
            const scada_write_result got = busy.value_or(scada_write_result{});
            ADD_FAILURE() << "no BUSY for the last: status " << int{got.status}
                          << ", protocol_error " << got.protocol_error;
            return std::nullopt;
        }
        return busy->request_id;
    }

    static std::size_t count_of(std::string_view text, std::string_view what) {
        std::size_t count = 0;
        for (std::size_t at = text.find(what); at != std::string_view::npos;
             at = text.find(what, at + what.size())) {
            ++count;
        }
        return count;
    }

    // Takes the results of the orders held: success when each is ABORTED
    // NOT_STARTED, one per request (HELD ids, none twice, none the BUSY
    // one), completed no later than `before_ms` (a time of day in ms,
    // UTC, as `record_times_ms` reads a log record's), and nothing follows.
    static ::testing::AssertionResult aborted_once(Requester& requester,
                                                   std::uint64_t busy_id,
                                                   std::int64_t before_ms) {
        constexpr std::int64_t DAY_MS = 86'400'000;
        constexpr std::int64_t MS_NS = 1'000'000;
        constexpr std::int64_t WITHIN_MS = 60'000;
        std::vector<std::uint64_t> ids{busy_id};
        for (std::size_t taken = 0; taken < HELD; ++taken) {
            const std::optional<scada_write_result> result =
                requester.result(0);
            if (!result.has_value()) {
                return ::testing::AssertionFailure() << taken << " results";
            }
            if (result->status != SCADA_RESULT_ABORTED ||
                result->protocol_error != NOT_STARTED ||
                std::find(ids.begin(), ids.end(), result->request_id) !=
                    ids.end()) {
                return ::testing::AssertionFailure()
                       << "request " << result->request_id << ": status "
                       << int{result->status} << ", protocol_error "
                       << result->protocol_error;
            }
            ids.push_back(result->request_id);
            // Modulo a day: a record a little after the answer is a small
            // difference, one before it nearly a day.
            const std::int64_t at_ms =
                (result->completed_time_ns / MS_NS) % DAY_MS;
            if ((before_ms - at_ms + DAY_MS) % DAY_MS > WITHIN_MS) {
                return ::testing::AssertionFailure()
                       << "answered at " << at_ms << " ms, after " << before_ms;
            }
        }
        // The driver has ended: anything more would be queued already.
        constexpr std::chrono::milliseconds LOOK{100};
        if (requester.result(0, LOOK).has_value()) {
            return ::testing::AssertionFailure() << "a result more";
        }
        return ::testing::AssertionSuccess();
    }
};

TEST_F(Commands, ASetpointIsWrittenOnceAndAnsweredOk) {
    // D-181: each request that passes the checks is sent once, answered OK,
    // and read back: the point reads the last value written.
    std::optional<Running> running = run({});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    for (const std::int64_t value : {50, 51, 52}) {
        EXPECT_TRUE(
            answered(requester, direct(target, value), SCADA_RESULT_OK, 0))
            << running->driver.err();
    }
    EXPECT_EQ(writes(running->sim, 3U), 3U) << running->sim.out();
    EXPECT_TRUE(eventually(handle("d1.v"), [](const scada_value& value) {
        return std::bit_cast<std::int64_t>(value.value) == 52;
    }));
    EXPECT_EQ(writes(running->sim, 3U), 3U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AWriteNotAnsweredTimesOutAndIsNeverSentAgain) {
    // 8.9, conformance test 25: the device takes the write and never
    // answers it. The result is TIMEOUT NO_RESPONSE, executed or not
    // unknown; the write reached the device once; the stream is reset
    // (7.3), and the driver polls on after a reconnect.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.v"), 50),
                         SCADA_RESULT_TIMEOUT, NO_RESPONSE))
        << running->driver.err();
    EXPECT_TRUE(says(running->sim, "peer reset")) << running->sim.out();
    // Polled again after the reconnect, and the write not sent again.
    const std::size_t before = count_of(running->sim.out(), "request ");
    EXPECT_TRUE(running->sim.wait_for_output(
        [before](std::string_view out) {
            return count_of(out, "request ") > before;
        },
        WAIT_LIMIT));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AWriteAGatewayForwardedWithoutAnswerIsATimeOut) {
    // R-19 (D-182), conformance test 46: the gateway forwarded the write and
    // its unit did not answer (0x0B). TIMEOUT NO_RESPONSE, the write sent
    // exactly once and not retried, the connection kept (no peer close).
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--target-silent-write", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    EXPECT_TRUE(answered(requester, direct(target, 50), SCADA_RESULT_TIMEOUT,
                         NO_RESPONSE))
        << running->driver.err();
    // The next write is answered: the same connection still serves it.
    EXPECT_TRUE(answered(requester, direct(target, 51), SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(running->sim, 2U), 2U) << running->sim.out();
    EXPECT_FALSE(has(running->sim.out(), "peer ")) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AWriteAGatewayDidNotForwardIsCommFail) {
    // R-19: 0x0A, not forwarded: REJECTED COMM_FAIL, sent once.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--unreachable-write", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.v"), 50),
                         SCADA_RESULT_REJECTED, COMM_FAIL))
        << running->driver.err();
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, TheStopCompletesAWriteAlreadySent) {
    // DI 10 step 3, the committee's MUST 2 (D-181): the write is sent and
    // its answer held when the stop comes. The worker does not abandon it:
    // the connection stays open (no close within 500 ms) until the
    // simulator answers, and the answer is read before the driver's orderly
    // close. Its result, OK, is answered before the process detaches and
    // exits, and the run stops cleanly.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ASSERT_EQ(requester.post(0, direct(requester.handle("d1.v"), 50)),
              SCADA_OK);
    EXPECT_TRUE(stopped_while_held(*running, 1, true));
    EXPECT_TRUE(answered_before_close(running->sim.out()));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    // Posted before the exit.
    EXPECT_TRUE(only_ok(requester)) << running->driver.err();
}

TEST_F(Commands, TheStopCompletesAListAlreadyStarted) {
    // DI 10 step 3, MUST 2 (D-181): a list of two writes, its first sent
    // and held when the stop comes. The worker steps on until the list is
    // done: the second write is sent after the first's answer, the list's
    // result, OK, is answered, and the run stops.
    std::optional<Running> running =
        run({"--write-list", "2"}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ASSERT_EQ(requester.post(0, direct(requester.handle("d1.v"), 50)),
              SCADA_OK);
    EXPECT_TRUE(stopped_while_held(*running, 2, false));
    EXPECT_EQ(writes(running->sim, 2U), 2U) << running->sim.out();
    EXPECT_TRUE(only_ok(requester)) << running->driver.err();
}

TEST_F(Commands, TheStopBudgetHoldsAWriteLongerThanItsFixedPart) {
    // DI 10, the committee's MUST 4 (D-181): the device's write time-out is
    // 6 s, and it answers a write 5 s after it came. The stop budget the
    // driver logs at its start is 2 s plus the list's whole wait (6 s and
    // the 20 ms margin of a stream). A write sent before SIGTERM is
    // answered OK and the run stops cleanly, where a fixed 2 s budget
    // would end it as an overrun with the write unanswered.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--delay-writes", "1", "5000"},
            {"--timeout-ms", "6000"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    EXPECT_TRUE(logs(running->driver, R"(STOP_BUDGET_MS="8020")"))
        << running->driver.err();
    Requester& requester = *running->requester;
    ASSERT_EQ(requester.post(0, direct(requester.handle("d1.v"), 50)),
              SCADA_OK);
    ASSERT_TRUE(says(running->sim, "delayed 1")) << running->sim.out();
    ASSERT_TRUE(stopping(running->driver));
    EXPECT_TRUE(ends_with(running->driver, 0));
    EXPECT_FALSE(has(running->driver.err(), "driver-stop-overrun"))
        << running->driver.err();
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(only_ok(requester)) << running->driver.err();
}

TEST_F(Commands, ChecksTwoToFourAnswerWithTheirReasons) {
    std::optional<Running> running = run({});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    // Check 2: a tag that is no point of this driver.
    EXPECT_TRUE(answered(requester, direct(requester.handle("out1.mode"), 1),
                         SCADA_RESULT_REJECTED, UNKNOWN_TARGET));
    // Check 3: a SELECT of a direct output.
    scada_write_request select = direct(target, 1);
    select.operation = SCADA_OP_SELECT;
    EXPECT_TRUE(answered(requester, select, SCADA_RESULT_REJECTED,
                         WRONG_CONTROL_MODEL));
    // Check 4: above the output's maximum.
    EXPECT_TRUE(answered(requester, direct(target, 101), SCADA_RESULT_REJECTED,
                         INVALID_VALUE));
    EXPECT_EQ(writes(running->sim, 0U), 0U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, Check5AutoInManualIsNotAuthorised) {
    std::optional<Running> running = run({});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    // Check 5: the mode is MANUAL, the request AUTO.
    EXPECT_TRUE(answered(requester, direct(target, 1, SCADA_SOURCE_AUTO),
                         SCADA_RESULT_NOT_AUTHORISED, 0));
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, Check6ThePanelInLocalRefusesAuto) {
    std::optional<Running> running = run({"--local-panel", "area.panel"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    // AUTO, its mode AUTO, the panel in local.
    ASSERT_TRUE(requester.write_int("out1.mode", AUTO));
    ASSERT_TRUE(requester.write_bool("area.panel", true));
    EXPECT_TRUE(answered(requester, direct(target, 1, SCADA_SOURCE_AUTO),
                         SCADA_RESULT_NOT_AUTHORISED, LOCAL_AUTHORITY));
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, Check6ThePanelInRemoteLetsAutoThrough) {
    std::optional<Running> running = run({"--local-panel", "area.panel"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    ASSERT_TRUE(requester.write_int("out1.mode", AUTO));
    EXPECT_TRUE(answered(requester, direct(target, 1, SCADA_SOURCE_AUTO),
                         SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AFullChannelAnswersBusy) {
    // Check 10 (2.4): one order in flight per channel. Requests that come
    // in one wake are taken before any outcome is read, so all but the
    // first of them are BUSY.
    std::optional<Running> running = run({}, {"--max-pending-writes", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    constexpr std::size_t REQUESTS = 8;
    ASSERT_EQ(requester.post_all(0, std::vector<scada_write_request>(
                                        REQUESTS, direct(target, 5))),
              SCADA_OK);
    const auto [busy, executed] = count_busy(requester, REQUESTS);
    EXPECT_TRUE(busy + executed == REQUESTS && busy >= 1U && executed >= 1U)
        << busy << " busy, " << executed << " executed";
    EXPECT_EQ(writes(running->sim, executed), executed) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AResultNotPostedByItsRequestsExpiryIsCounted) {
    // A result queue of one record that the requester does not empty: the
    // second result is refused full, posted again at each wake until its
    // request's expiry, then counted in answers_dropped (8.8).
    std::optional<Running> running = run({}, {}, 1);
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    constexpr std::chrono::milliseconds LIFETIME{300};
    ASSERT_EQ(requester.post(0, direct(target, 1), LIFETIME), SCADA_OK);
    ASSERT_EQ(requester.post(0, direct(target, 2), LIFETIME), SCADA_OK);
    EXPECT_TRUE(
        eventually(handle("sys.proc.drv-test.answers_dropped"),
                   [](const scada_value& value) { return value.value == 1; }));
    EXPECT_EQ(requester.result(0).value_or(scada_write_result{}).status,
              SCADA_RESULT_OK);
    EXPECT_EQ(writes(running->sim, 2U), 2U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

// The stop (DI 10, D-151; review M1): the command thread stops before the
// workers and answers every order they did not answer ABORTED NOT_STARTED,
// once. The channel's worker hangs deaf to the stop, so the run ends
// after the stop's budget (2 s) with "channel did not stop": the answers
// come before that record, which they would not if the workers were
// stopped first. A connect time-out of 10 s keeps the stall limit (30 s)
// out of the way.
TEST_F(Commands, TheStopAnswersEveryOrderInFlightAbortedOnce) {
    std::optional<Running> running = run({}, hangs_holding(), RESULTS, "10000");
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::optional<std::uint64_t> busy =
        hold_orders(*running, requester.handle("d1.v"));
    ASSERT_TRUE(busy.has_value()) << running->driver.err();
    ASSERT_TRUE(running->driver.send_signal(SIGTERM));
    EXPECT_TRUE(ends_with(running->driver, EXIT_STALL));
    const std::vector<std::int64_t> overrun =
        record_times_ms(running->driver.err(), "driver-stop-overrun");
    ASSERT_EQ(overrun.size(), 1U) << running->driver.err();
    EXPECT_TRUE(aborted_once(requester, busy.value_or(0), overrun[0]))
        << running->driver.err();
}

// A stall (2.6) stops the command thread first too, before it logs the
// stall: a connect time-out of 2 s, so a stall limit of 6 s.
TEST_F(Commands, AStallAnswersEveryOrderInFlightAbortedOnce) {
    std::optional<Running> running = run({}, hangs_holding(), RESULTS, "2000");
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::optional<std::uint64_t> busy =
        hold_orders(*running, requester.handle("d1.v"));
    ASSERT_TRUE(busy.has_value()) << running->driver.err();
    EXPECT_TRUE(ends_with(running->driver, EXIT_STALL));
    const std::vector<std::int64_t> stall =
        record_times_ms(running->driver.err(), R"(MESSAGE_ID="driver-stall")");
    ASSERT_EQ(stall.size(), 1U) << running->driver.err();
    EXPECT_TRUE(aborted_once(requester, busy.value_or(0), stall[0]))
        << running->driver.err();
}

}  // namespace
}  // namespace scada::test::driver_it
