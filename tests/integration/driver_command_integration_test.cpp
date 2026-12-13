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
#include <condition_variable>
#include <csignal>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGUSR1 is POSIX's, declared here
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

constexpr std::int64_t RUNNING = 3;
constexpr std::int64_t DEMOTED = 4;
constexpr std::int64_t MISMATCH = 5;
// A READ_NOW probe starts the identity check at once (PR 219 B1).
constexpr std::chrono::milliseconds MISMATCH_WITHIN{1000};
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
constexpr std::int32_t REJECTED_INTERLOCK = 20 << REASON_SHIFT;
// The test protocol's exception codes, kept in the result's lower half
// (DI 8.8, R-4).
constexpr std::int32_t BUSY_CODE = 0x06;
constexpr std::int32_t UNREACHABLE_CODE = 0x0A;
constexpr std::int32_t TARGET_SILENT_CODE = 0x0B;
constexpr std::int32_t DEVICE_FAULT = 31 << REASON_SHIFT;
constexpr std::int32_t NOT_SELECTED = 13 << REASON_SHIFT;
constexpr std::uint32_t RESULTS = 1024;  // a result queue's records
constexpr std::int64_t ABOVE_MAX = 101;  // check 4 refuses it (`--max 100`)
// The id of the first request of `cmd.test.cmd`, queue 0 of the tag set
// (queue ids in name order): ((0 + 1) << 48) | 0 (TD 9.4, layout version 2).
constexpr std::uint64_t FIRST_ID_OF_QUEUE_ZERO = std::uint64_t{1} << 48U;

// d1 on unit 1 with its point `v`, the target of the setpoint `out1`
// (at most 100), whose mode tag `out1.mode` and the panel input
// `area.panel` are the requester's. With `second_device_`, d2 on unit 2
// too, the target of `out2`, its mode tag `out2.mode`; with
// `second_channel_`, d2 is on a channel of its own, `line2`, served by a
// second simulator started with `second_sim_`.
class Commands : public DriverProcess {
private:
    bool second_device_ = false;
    bool second_channel_ = false;
    std::vector<std::string> second_sim_;
    std::string second_timeout_ms_ = "500";
    std::vector<std::string> second_extra_;  // after d2's output
    // The driver's command line of the last `run`.
    std::vector<std::string> last_args_;
    bool identified_ = false;                // d1 has `identify`
    std::vector<std::string> extra_points_;  // tags of d1's further points
    // out1's kind and its options, after `--output out1`.
    std::vector<std::string> output_kind_{"setpoint", "--max", "100"};

protected:
    // The next `run` has d2 too, on line1, with `extra` after its output
    // and its time-out `timeout_ms`.
    void with_second_device(std::vector<std::string> extra = {},
                            std::string timeout_ms = "500") {
        second_device_ = true;
        second_extra_ = std::move(extra);
        second_timeout_ms_ = std::move(timeout_ms);
    }
    // The next `run` has d2 on line2, its simulator started with `sim`,
    // its time-out `timeout_ms`.
    void with_second_channel(std::vector<std::string> sim,
                             std::string timeout_ms) {
        second_device_ = true;
        second_channel_ = true;
        second_sim_ = std::move(sim);
        second_timeout_ms_ = std::move(timeout_ms);
    }
    // The next `run`'s d1 has an identity check (its `device_extra`): the
    // tag set lists its identity tags (11.1).
    void with_identity() { identified_ = true; }
    // The next `run`'s d1 has the further points `names` (tags d1.<name>),
    // which its `device_extra` declares.
    void with_points(std::vector<std::string> names) {
        extra_points_ = std::move(names);
    }
    // The next `run`'s out1 is of `kind` (its kind and options) instead of
    // a setpoint at most 100.
    void with_output_kind(std::vector<std::string> kind) {
        output_kind_ = std::move(kind);
    }
    // The tags of d1's points: d1.v and those of `with_points`.
    [[nodiscard]] std::vector<std::string> d1_points() const {
        std::vector<std::string> points{"d1.v"};
        for (const std::string& name : extra_points_) {
            points.push_back("d1." + name);
        }
        return points;
    }
    [[nodiscard]] const std::vector<std::string>& last_args() const {
        return last_args_;
    }

    struct Running {
        ChildProcess sim;
        ChildProcess driver;
        std::unique_ptr<Requester> requester;
        std::optional<ChildProcess> sim2;
    };

    std::optional<Running> run(
        const std::vector<std::string>& output_extra,
        const std::vector<std::string>& channel_extra = {},
        std::uint32_t result_capacity = RESULTS,
        const std::string& connect_ms = "1000",
        const std::vector<std::string>& sim_extra = {},
        const std::vector<std::string>& device_extra = {}) {
        std::vector<std::pair<std::string, std::string>> own{
            {"out1.mode", "int64"}, {"area.panel", "bool"}};
        std::vector<std::string> points = d1_points();
        std::vector<std::string> sim_args{"--set", "1", "0", "0", "5"};
        std::vector<std::string> second;
        if (second_device_) {
            own.emplace_back("out2.mode", "int64");
            points.emplace_back("d2.v");
            sim_args = joined(sim_args, std::vector<std::string>{
                                            "--set", "2", "0", "0", "5"});
            second = joined(device("d2", 2, "0", second_timeout_ms_),
                            std::vector<std::string>{
                                "--output", "out2", "setpoint", "--max", "100"},
                            second_extra_);
        }
        with_requester({.sources = {"cmd"},
                        .tags = own,
                        .result_capacity = result_capacity});
        std::vector<ChannelTags> channels{{.name = "line1", .tags = points}};
        if (identified_) {
            channels[0].identified = {"d1"};
        }
        if (second_channel_) {
            channels[0].tags = {"d1.v"};
            channels.push_back({.name = "line2", .tags = {"d2.v"}});
        }
        start_tagd(channels);
        // Before the driver, as `scada-cmd` runs before it: a tag of a
        // process not attached yet reads as missing until the driver looks
        // for its region again, about a second later (TD 8.4), and check 5
        // fails closed meanwhile.
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"});
        if (requester == nullptr ||
            !requester->write_int("out1.mode", MANUAL) ||
            !requester->write_bool("area.panel", false) ||
            (second_device_ && !requester->write_int("out2.mode", MANUAL))) {
            ADD_FAILURE() << "no requester";
            return std::nullopt;
        }
        std::optional<ChildProcess> sim =
            start_sim(joined(sim_args, sim_extra));
        if (!sim.has_value()) {
            return std::nullopt;
        }
        std::optional<ChildProcess> sim2 =
            second_channel_
                ? start_sim(joined(
                      std::vector<std::string>{"--set", "2", "0", "0", "5"},
                      second_sim_))
                : std::nullopt;
        if (second_channel_) {
            if (!sim2.has_value()) {
                return std::nullopt;
            }
            second =
                joined(tcp_channel("line2", port_of(*sim2), "1000"), second);
        }
        std::vector<std::string> args{"--source", "cmd"};
        args = joined(args, tcp_channel("line1", port_of(*sim), connect_ms),
                      channel_extra, device("d1", 1, "0"), device_extra,
                      std::vector<std::string>{"--output", "out1"},
                      output_kind_, output_extra, second);
        last_args_ = args;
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
        for (const char* const name : {"d1", "d2"}) {
            if (std::string_view(name) == "d2" && !second_device_) {
                break;
            }
            if (!eventually(handle(std::string("sys.dev.") + name + ".state"),
                            [](const scada_value& value) {
                                return std::bit_cast<std::int64_t>(
                                           value.value) == RUNNING;
                            })) {
                ADD_FAILURE() << name << " did not run: " << driver->err();
                return std::nullopt;
            }
        }
        return Running{.sim = std::move(*sim),
                       .driver = std::move(*driver),
                       .requester = std::move(requester),
                       .sim2 = std::move(sim2)};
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

    // An operator's READ_NOW of `target` (8.14).
    static scada_write_request read_now(std::uint32_t target) {
        scada_write_request request = direct(target, 0);
        request.operation = SCADA_OP_READ_NOW;
        return request;
    }

    // d1 is MISMATCH within a second, and d1.v reads `kept`, not GOOD.
    // MISMATCH keeps the tag's last value: had a swapped device's value
    // been published, d1.v would read it now.
    ::testing::AssertionResult mismatched_keeping(std::int64_t kept) {
        if (!eventually(
                handle("sys.dev.d1.state"),
                [](const scada_value& value) {
                    return std::bit_cast<std::int64_t>(value.value) == MISMATCH;
                },
                MISMATCH_WITHIN)) {
            return ::testing::AssertionFailure() << "d1 is not MISMATCH";
        }
        const scada_value shown =
            try_read(handle("d1.v")).value_or(scada_value{});
        if (std::bit_cast<std::int64_t>(shown.value) != kept ||
            shown.quality == SCADA_QUALITY_GOOD) {
            return ::testing::AssertionFailure()
                   << "d1.v reads " << std::bit_cast<std::int64_t>(shown.value)
                   << ", quality " << static_cast<int>(shown.quality);
        }
        return ::testing::AssertionSuccess();
    }

    // True once d1's state tag reads `state`.
    bool d1_is(std::int64_t state) {
        return eventually(
            handle("sys.dev.d1.state"), [state](const scada_value& value) {
                return std::bit_cast<std::int64_t>(value.value) == state;
            });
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

    // True once the simulator took a connection after its line `after`
    // and was sent a request on it, within the wait's limit.
    static bool polled_after(ChildProcess& sim, std::string_view after) {
        return sim.wait_for_output(
            [after](std::string_view out) {
                const std::size_t accepted =
                    out.find("accepted", out.find(after));
                return accepted != std::string_view::npos &&
                       out.find("request ", accepted) != std::string_view::npos;
            },
            WAIT_LIMIT);
    }

    // After SIGUSR2 ended the simulator's stop of reading: the driver's
    // reset had arrived (`reading again, reset`), the simulator read on to
    // the connection's end, took a new one and was polled on it, and the
    // write was executed at most once: the frame its kernel took before the
    // reset, never a copy sent again (D-235).
    static ::testing::AssertionResult reset_and_never_sent_again(
        ChildProcess& sim) {
        if (!sim.send_signal(SIGUSR2) || !says(sim, "reading again, reset")) {
            return ::testing::AssertionFailure()
                   << "no reset before the result: " << sim.out();
        }
        // Linux hands over the data queued before the reset, then the end
        // of the stream: `peer closed` or `peer reset`.
        if (!polled_after(sim, "reading again, reset")) {
            return ::testing::AssertionFailure()
                   << "no new connection polled: " << sim.out();
        }
        if (count_of(sim.out(), "write ") > 1) {
            return ::testing::AssertionFailure()
                   << "the write was sent again: " << sim.out();
        }
        return ::testing::AssertionSuccess();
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
    // driver is stopped, and its workers told so (its record); with
    // `kept`, the connection is still open then (the write is not
    // abandoned; `answered_before_close` checks the rest without a fixed
    // wait, the committee's note on PR 214); then each of the `writes`
    // held answers is released in turn, the next write held after each
    // but the last, and the driver exits 0 after an orderly close.
    static ::testing::AssertionResult stopped_while_held(Running& running,
                                                         std::size_t count,
                                                         bool kept) {
        ChildProcess& sim = running.sim;
        if (!says(sim, "held 1")) {
            return ::testing::AssertionFailure()
                   << "no held write: " << sim.out();
        }
        if (const ::testing::AssertionResult stopped = stopping(running.driver);
            !stopped) {
            return stopped;
        }
        if (!logs(running.driver, "driver-commands-stopping")) {
            return ::testing::AssertionFailure() << running.driver.err();
        }
        if (kept && has(sim.out(), "peer ")) {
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

    // The next result is `status` with `error`.
    static ::testing::AssertionResult next_answer_is(Requester& requester,
                                                     std::uint8_t status,
                                                     std::int32_t error) {
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value()) {
            return ::testing::AssertionFailure()
                   << "no result (expected status " << int{status}
                   << ", protocol_error " << error << ")";
        }
        if (result->status == status && result->protocol_error == error) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }

    // The panel goes local and A's answer is released: A is OK, B is
    // NOT_AUTHORISED LOCAL_AUTHORITY at its first byte (R-21), nothing more
    // is answered, and the device saw A's write only.
    static ::testing::AssertionResult refused_once_the_panel_is_local(
        Running& running) {
        Requester& requester = *running.requester;
        if (!requester.write_bool("area.panel", true) ||
            !running.sim.send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << "no panel or release";
        }
        if (const ::testing::AssertionResult first =
                next_answer_is(requester, SCADA_RESULT_OK, 0);
            !first) {
            return first;
        }
        if (const ::testing::AssertionResult second = next_answer_is(
                requester, SCADA_RESULT_NOT_AUTHORISED, LOCAL_AUTHORITY);
            !second) {
            return second;
        }
        if (!nothing_more(requester)) {
            return ::testing::AssertionFailure() << "a result more";
        }
        return wrote(running.sim, 1);
    }

    // Out1 in AUTO; A, an AUTO write of 50 to `target`, sent and its answer
    // held; B, an AUTO write of 51, admitted behind it.
    static ::testing::AssertionResult auto_held_and_queued(
        Running& running, std::uint32_t target) {
        Requester& requester = *running.requester;
        if (!requester.write_int("out1.mode", AUTO)) {
            return ::testing::AssertionFailure() << "no mode";
        }
        if (const int code =
                requester.post(0, direct(target, 50, SCADA_SOURCE_AUTO));
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        if (!says(running.sim, "held 1")) {
            return ::testing::AssertionFailure() << running.sim.out();
        }
        constexpr std::int64_t QUEUED_VALUE = 51;
        return admitted(requester,
                        {direct(target, QUEUED_VALUE, SCADA_SOURCE_AUTO)},
                        target);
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
    // An operator's SELECT of `value` on `target`, answered OK; its request
    // id, which its OPERATE names. Nothing when it was not answered OK.
    static std::optional<std::uint64_t> selected(Requester& requester,
                                                 std::uint32_t target,
                                                 std::int64_t value) {
        scada_write_request select = direct(target, value);
        select.operation = SCADA_OP_SELECT;
        if (requester.post(0, select) != SCADA_OK) {
            return std::nullopt;
        }
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value() || result->status != SCADA_RESULT_OK ||
            result->protocol_error != 0) {
            return std::nullopt;
        }
        return result->request_id;
    }
    // The driver run with `options` and an operator's selection of 42 on
    // d1.v made: where it is, and its id. Nothing if any step failed.
    // The driver started again with the same arguments, once its command
    // thread runs and d1 is RUNNING in this life (not the value the killed
    // driver left, which reads OWNER_DOWN).
    std::optional<ChildProcess> restarted() {
        std::optional<ChildProcess> again = start_driver(last_args());
        if (!again.has_value() ||
            !logs(*again, R"(MESSAGE_ID="driver-commands-running")")) {
            ADD_FAILURE() << "no second driver";
            return std::nullopt;
        }
        if (!eventually(
                handle("sys.dev.d1.state"), [](const scada_value& value) {
                    return !owner_down(value) &&
                           std::bit_cast<std::int64_t>(value.value) == RUNNING;
                })) {
            ADD_FAILURE() << "d1 did not run again: " << again->err();
            return std::nullopt;
        }
        return again;
    }

    struct Selected {
        Running running;
        std::uint32_t target = 0;
        std::uint64_t selection = 0;
    };
    std::optional<Selected> run_selected(
        const std::vector<std::string>& options) {
        std::optional<Running> running = run(options);
        if (!running.has_value()) {
            return std::nullopt;
        }
        const std::uint32_t target = running->requester->handle("d1.v");
        const std::optional<std::uint64_t> selection =
            selected(*running->requester, target, 42);
        if (!selection.has_value()) {
            ADD_FAILURE() << "no selection: " << running->driver.err();
            return std::nullopt;
        }
        return Selected{.running = std::move(*running),
                        .target = target,
                        .selection = *selection};
    }
    // The OPERATE of `value` on `target` naming SELECT `selection`.
    static scada_write_request operate(std::uint32_t target, std::int64_t value,
                                       std::uint64_t selection) {
        scada_write_request request = direct(target, value);
        request.operation = SCADA_OP_OPERATE;
        request.select_request_id = selection;
        return request;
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

    // Takes `count` results; fewer if they do not come.
    static std::vector<scada_write_result> results(Requester& requester,
                                                   std::size_t count) {
        std::vector<scada_write_result> taken;
        for (std::size_t index = 0; index < count; ++index) {
            const std::optional<scada_write_result> result =
                requester.result(0);
            if (!result.has_value()) {
                break;
            }
            taken.push_back(*result);
        }
        return taken;
    }

    // How many of `taken` are `status` with `error`.
    static std::size_t counted(const std::vector<scada_write_result>& taken,
                               std::uint8_t status, std::int32_t error) {
        return static_cast<std::size_t>(
            std::count_if(taken.begin(), taken.end(),
                          [status, error](const scada_write_result& result) {
                              return result.status == status &&
                                     result.protocol_error == error;
                          }));
    }

    // No two of `taken` answer one request.
    static bool once_each(const std::vector<scada_write_result>& taken) {
        std::vector<std::uint64_t> ids;
        for (const scada_write_result& result : taken) {
            if (std::find(ids.begin(), ids.end(), result.request_id) !=
                ids.end()) {
                return false;
            }
            ids.push_back(result.request_id);
        }
        return true;
    }

    // No result comes within a short look: the driver has ended, so
    // anything more would be queued already.
    static bool nothing_more(Requester& requester) {
        constexpr std::chrono::milliseconds LOOK{100};
        return !requester.result(0, LOOK).has_value();
    }

    // Posts `queued` and then a request check 4 refuses (above the
    // maximum) in one wake, and takes the refusal: the requests before it
    // were taken and admitted (8.2, check 10 passed).
    static ::testing::AssertionResult admitted(
        Requester& requester, std::vector<scada_write_request> queued,
        std::uint32_t refused_target) {
        queued.push_back(direct(refused_target, ABOVE_MAX));
        if (const int code = requester.post_all(0, queued); code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value() || result->status != SCADA_RESULT_REJECTED ||
            result->protocol_error != INVALID_VALUE) {
            const scada_write_result got =
                result.value_or(scada_write_result{});
            return ::testing::AssertionFailure()
                   << "no refusal: status " << int{got.status}
                   << ", protocol_error " << got.protocol_error;
        }
        return ::testing::AssertionSuccess();
    }

    // Posts a write of 50 to `target`, and `sim` says `line` (by default,
    // that it holds its answer).
    static ::testing::AssertionResult held_write(
        Requester& requester, ChildProcess& sim, std::uint32_t target,
        std::string_view line = "held 1") {
        if (const int code = requester.post(0, direct(target, 50));
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        if (!says(sim, line)) {
            return ::testing::AssertionFailure() << sim.out();
        }
        return ::testing::AssertionSuccess();
    }
    static ::testing::AssertionResult held_write(Running& running,
                                                 std::uint32_t target) {
        return held_write(*running.requester, running.sim, target);
    }

    // SIGTERM and the record that the workers were told.
    static ::testing::AssertionResult told_to_stop(ChildProcess& driver) {
        if (const ::testing::AssertionResult stopped = stopping(driver);
            !stopped) {
            return stopped;
        }
        if (!logs(driver, "driver-commands-stopping")) {
            return ::testing::AssertionFailure() << driver.err();
        }
        return ::testing::AssertionSuccess();
    }

    // The driver exits 0 without an overrun.
    static ::testing::AssertionResult ended_cleanly(ChildProcess& driver) {
        if (const ::testing::AssertionResult ended = ends_with(driver, 0);
            !ended) {
            return ended;
        }
        if (has(driver.err(), "driver-stop-overrun")) {
            return ::testing::AssertionFailure() << driver.err();
        }
        return ::testing::AssertionSuccess();
    }

    // A driver started again with `args` attaches, the library answers the
    // request left in the queue ABORTED, and the driver stops cleanly.
    ::testing::AssertionResult drained_at_next_attach(
        Requester& requester, const std::vector<std::string>& args) {
        std::optional<ChildProcess> again = start_driver(args);
        if (!again.has_value() ||
            !logs(*again, R"(MESSAGE_ID="driver-commands-running")")) {
            return ::testing::AssertionFailure() << "no second driver";
        }
        const scada_write_result drained =
            requester.result(0).value_or(scada_write_result{});
        if (drained.status != SCADA_RESULT_ABORTED) {
            return ::testing::AssertionFailure()
                   << "status " << int{drained.status};
        }
        return stops_cleanly(*again);
    }

    // SIGTERM, the record that the workers were told, and the release of
    // the held answer.
    static ::testing::AssertionResult stop_then_release(Running& running) {
        if (const ::testing::AssertionResult told =
                told_to_stop(running.driver);
            !told) {
            return told;
        }
        if (!running.sim.send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << "no SIGUSR1 sent";
        }
        return ::testing::AssertionSuccess();
    }

    // Exactly `count` results come, `executed` of them OK and `aborted` ABORTED
    // NOT_STARTED, none for one request twice, and nothing after them.
    static ::testing::AssertionResult answers(Requester& requester,
                                              std::size_t count,
                                              std::size_t executed,
                                              std::size_t aborted) {
        const std::vector<scada_write_result> taken = results(requester, count);
        const std::size_t oks = counted(taken, SCADA_RESULT_OK, 0);
        const std::size_t aborts =
            counted(taken, SCADA_RESULT_ABORTED, NOT_STARTED);
        if (taken.size() != count || oks != executed || aborts != aborted ||
            !once_each(taken) || !nothing_more(requester)) {
            return ::testing::AssertionFailure()
                   << taken.size() << " results, " << oks << " OK, " << aborts
                   << " aborted";
        }
        return ::testing::AssertionSuccess();
    }

    // Exactly `count` writes reached the simulator.
    static ::testing::AssertionResult wrote(ChildProcess& sim,
                                            std::size_t count) {
        const std::size_t seen = writes(sim, count);
        if (seen != count) {
            return ::testing::AssertionFailure()
                   << seen << " writes: " << sim.out();
        }
        return ::testing::AssertionSuccess();
    }

    // SIGTERM; the `count` queued orders are answered ABORTED NOT_STARTED,
    // and nothing else, while the first write is still held; then its
    // answer is released.
    static ::testing::AssertionResult aborted_while_held(Running& running,
                                                         std::size_t count) {
        if (const ::testing::AssertionResult told =
                told_to_stop(running.driver);
            !told) {
            return told;
        }
        if (const ::testing::AssertionResult aborted =
                answers(*running.requester, count, 0, count);
            !aborted) {
            return aborted;
        }
        if (!running.sim.send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << "no SIGUSR1 sent";
        }
        return ::testing::AssertionSuccess();
    }

    // Two results, a TIMEOUT NO_RESPONSE and an OK, whichever first.
    static ::testing::AssertionResult timed_out_then_ok(Requester& requester) {
        const std::vector<scada_write_result> taken = results(requester, 2);
        if (counted(taken, SCADA_RESULT_TIMEOUT, NO_RESPONSE) != 1 ||
            counted(taken, SCADA_RESULT_OK, 0) != 1) {
            return ::testing::AssertionFailure() << taken.size() << " results";
        }
        return ::testing::AssertionSuccess();
    }

    // Two writes reached `sim`, the second after the reset of the stream.
    static ::testing::AssertionResult second_write_after_reset(
        ChildProcess& sim) {
        if (const ::testing::AssertionResult two = wrote(sim, 2); !two) {
            return two;
        }
        const std::string out = sim.out();
        const std::size_t reset = out.find("peer reset");
        if (reset == std::string::npos ||
            out.find("write 2", reset) == std::string::npos) {
            return ::testing::AssertionFailure() << out;
        }
        return ::testing::AssertionSuccess();
    }

    // The held first step's answer is released: the list's second step is
    // the one request sent after it (and held); then its answer too.
    static ::testing::AssertionResult only_next_step_sent(ChildProcess& sim) {
        const std::size_t before = count_of(sim.out(), "request ");
        if (!sim.send_signal(SIGUSR1) || !says(sim, "held 2")) {
            return ::testing::AssertionFailure() << sim.out();
        }
        if (count_of(sim.out(), "request ") != before + 1) {
            return ::testing::AssertionFailure() << "more sent: " << sim.out();
        }
        if (!sim.send_signal(SIGUSR1)) {
            return ::testing::AssertionFailure() << "no SIGUSR1 sent";
        }
        return ::testing::AssertionSuccess();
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

TEST_F(Commands, AWriteThatTimesOutIsResetBeforeItsResultAndNotSentAgain) {
    // DI conformance test 24 (7.3, D-235), what loopback can show: the
    // simulator stops reading with the write in its socket and reads again
    // only after the result. The result is TIMEOUT NO_RESPONSE, outcome
    // unknown; the driver reset the connection before it; the driver
    // connects again and polls on; the write is executed at most once, the
    // frame the simulator's kernel had acknowledged, and never sent again.
    // A device that acknowledged a frame can still execute it late: hence
    // the unknown outcome. That the reset discards a frame not yet
    // acknowledged is not shown: loopback acknowledges a small frame at
    // once (D-235).
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--stop-reading-at-write", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ChildProcess& sim = running->sim;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.v"), 50),
                         SCADA_RESULT_TIMEOUT, NO_RESPONSE))
        << running->driver.err();
    ASSERT_TRUE(says(sim, "stopped reading")) << sim.out();
    EXPECT_TRUE(reset_and_never_sent_again(sim));
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
    // Counted again once the driver has ended: no late copy.
    EXPECT_LE(count_of(sim.out(), "write "), 1U) << sim.out();
}

TEST_F(Commands, AConnectionLostWhileAWriteWaitsIsNoResponseAndNotSentAgain) {
    // DI conformance test 25: the device executes the write and the
    // connection ends before its answer. TIMEOUT NO_RESPONSE, executed or
    // not unknown; the driver connects again and polls on; the write is
    // not sent again.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--close-at-write", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ChildProcess& sim = running->sim;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.v"), 50),
                         SCADA_RESULT_TIMEOUT, NO_RESPONSE))
        << running->driver.err();
    ASSERT_TRUE(says(sim, "closed")) << sim.out();
    EXPECT_TRUE(polled_after(sim, "closed")) << sim.out();
    EXPECT_EQ(writes(sim, 1U), 1U) << sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
    EXPECT_EQ(count_of(sim.out(), "write "), 1U) << sim.out();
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
                         NO_RESPONSE | TARGET_SILENT_CODE))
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
                         SCADA_RESULT_REJECTED, COMM_FAIL | UNREACHABLE_CODE))
        << running->driver.err();
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, TheStopCompletesAWriteAlreadySent) {
    // DI 10 step 3, the committee's MUST 2 (D-181): the write is sent and
    // its answer held when the stop comes. The worker does not abandon it:
    // the connection stays open until the simulator answers, and the
    // answer is read before the driver's orderly close. Its result, OK, is
    // answered before the process detaches and exits, and the run stops
    // cleanly.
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
    // driver logs at its start is 2 s plus the longest single write's whole
    // wait (6 s and the 20 ms margin of a stream; D-286). A write sent before
    // SIGTERM is answered OK and the run stops cleanly, where a fixed 2 s
    // budget would end it as an overrun with the write unanswered.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--delay-writes", "1", "5000"},
            {"--timeout-ms", "6000"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    EXPECT_TRUE(logs(running->driver, R"(STOP_BUDGET_MS="8020")"));
    ASSERT_TRUE(held_write(*running->requester, running->sim,
                           running->requester->handle("d1.v"), "delayed 1"));
    ASSERT_TRUE(stopping(running->driver));
    EXPECT_TRUE(ended_cleanly(running->driver));
    EXPECT_TRUE(wrote(running->sim, 1));
    EXPECT_TRUE(only_ok(*running->requester));
}

TEST_F(Commands, TheStopBudgetHoldsTheListsOfTwoUnitsInTurn) {
    // The committee's re-check of PR 214 (D-181): two lists of three
    // writes, on d1 (unit 1) and d2 (unit 2), write time-out 2 s, writes of
    // a unit 100 ms apart. d1 answers its first write at once, then every
    // write 1.9 s after it; d2 every write 1.9 s after it. d2's list starts
    // while d1's waits for its pacing, and from then on the worker
    // completes the two in turn, about 9.5 s after the stop that comes now.
    // The budget is 2 s plus both lists' worst, 2 x 3 x (2 s + 20 ms margin
    // + 100 ms): 14720 ms. The longest list alone (8360 ms) would leave the
    // second unanswered.
    with_second_device({"--write-list", "3", "--write-interval-ms", "100"},
                       "2000");
    std::optional<Running> running =
        run({"--write-list", "3"}, {}, RESULTS, "1000",
            {"--delay-writes-from", "1", "1900", "2", "--delay-writes", "2",
             "1900"},
            {"--timeout-ms", "2000", "--write-interval-ms", "100"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    EXPECT_TRUE(logs(running->driver, R"(STOP_BUDGET_MS="14720")"));
    Requester& requester = *running->requester;
    ASSERT_EQ(requester.post_all(0, {direct(requester.handle("d1.v"), 50),
                                     direct(requester.handle("d2.v"), 60)}),
              SCADA_OK);
    // d1's first write answered, d2's first held: both lists in progress.
    ASSERT_TRUE(says(running->sim, "delayed 1") && stopping(running->driver));
    EXPECT_TRUE(ended_cleanly(running->driver));
    EXPECT_TRUE(answers(requester, 2, 2, 0));
    EXPECT_TRUE(wrote(running->sim, 6));
}

TEST_F(Commands, TheStopSendsNoOrderQueuedBehindAWriteInProgress) {
    // DI 10 steps 2 and 3, the committee's MUST 1 on PR 214 (D-181): A is
    // sent and its answer held; B and C are queued behind it, and a
    // request check 4 refuses after them says they were admitted. Then
    // SIGTERM, and A's answer: A is answered OK, B and C ABORTED
    // NOT_STARTED, once each; exactly one write reached the device, and
    // the run stops cleanly.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    ASSERT_TRUE(held_write(*running, target));
    ASSERT_TRUE(
        admitted(requester, {direct(target, 51), direct(target, 52)}, target));
    // B and C are answered by the stop's first part, while A is still held
    // (the committee's T2 on PR 214); then A's answer.
    ASSERT_TRUE(aborted_while_held(*running, 2));
    EXPECT_TRUE(ends_with(running->driver, 0));
    EXPECT_TRUE(answers(requester, 1, 1, 0));
    EXPECT_TRUE(wrote(running->sim, 1));
}

TEST_F(Commands, ARequestPostedAfterTheStopIsNeverTakenAndWaitsForTheDrain) {
    // DI 10 (D-181), the committee's MUST 2 on PR 214: once the command
    // thread has begun its stop it takes no request; one posted then stays
    // in its queue, is never sent, and the library answers it ABORTED when
    // the next driver attaches (TD 9.2), with still no write.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    ASSERT_TRUE(held_write(*running, target) && told_to_stop(running->driver));
    ASSERT_TRUE(requester.post(0, direct(target, 60)) == SCADA_OK &&
                running->sim.send_signal(SIGUSR1));
    EXPECT_TRUE(ended_cleanly(running->driver));
    EXPECT_TRUE(answers(requester, 1, 1, 0));
    // The next attach drains it; still no write.
    EXPECT_TRUE(drained_at_next_attach(requester, last_args()));
    EXPECT_TRUE(wrote(running->sim, 1));
}

// DI conformance test 28, tag database conformance test 17 with a driver:
// requests the driver has taken die with it, and are never executed
// again; requests left in its queue are answered ABORTED at its next
// attach and never executed.
// Heartbeats `requester` every 100 ms from a thread of its own until it
// goes out of scope. The test does not use the requester meanwhile.
class KeepBeating {
public:
    explicit KeepBeating(Requester& requester)
        : thread_([&requester](const std::stop_token& stop) {
              constexpr std::chrono::milliseconds BEAT{100};
              std::mutex mutex;
              std::condition_variable_any wake;
              std::unique_lock lock(mutex);
              while (!stop.stop_requested()) {
                  requester.heartbeat();
                  (void)wake.wait_for(lock, stop, BEAT, [] { return false; });
              }
          }) {}

private:
    std::jthread thread_;
};

class KilledWithRequests : public Commands {
protected:
    // The request ids of queue 0, in order of posting (TD 9.1).
    // The value of the request posted after the restart.
    static constexpr std::int64_t NEW_VALUE = 70;

    static constexpr std::uint64_t id_of(std::uint64_t posted) {
        return FIRST_ID_OF_QUEUE_ZERO + posted;
    }

    // True once every thread of process `pid` is stopped (state T in
    // /proc/<pid>/task/*/stat), within WAIT_LIMIT.
    static bool every_thread_stopped(int pid) {
        const std::filesystem::path tasks =
            std::filesystem::path("/proc") / std::to_string(pid) / "task";
        const auto end = std::chrono::steady_clock::now() + WAIT_LIMIT;
        while (std::chrono::steady_clock::now() < end) {
            bool all = true;
            std::error_code error;
            for (const auto& task :
                 std::filesystem::directory_iterator(tasks, error)) {
                std::ifstream stat(task.path() / "stat");
                std::string line;
                std::getline(stat, line);
                // The state follows the command name, which ends with the
                // last ')' and may hold spaces or parentheses.
                const std::size_t close = line.rfind(')');
                if (close == std::string::npos || close + 2 >= line.size() ||
                    line[close + 2] != 'T') {
                    all = false;
                    break;
                }
            }
            if (!error && all) {
                return true;
            }
            std::this_thread::yield();
        }
        return false;
    }

    // Stops the driver, posts `request` while the library still counts the
    // driver up (its heartbeat timeout, 3 s, has not passed: TD 9.3's
    // residual window), and kills it. The post is accepted into the
    // driver's queue, and no thread of the driver can take it.
    static ::testing::AssertionResult killed_after_posting(
        Running& running, const scada_write_request& request) {
        if (!running.driver.send_signal(SIGSTOP)) {
            return ::testing::AssertionFailure() << "no SIGSTOP sent";
        }
        // A SIGSTOP stops the threads one by one: until each shows it, the
        // command thread may still take the post (the C++ review of PR 283).
        if (!every_thread_stopped(running.driver.pid())) {
            return ::testing::AssertionFailure()
                   << "the driver's threads did not all stop";
        }
        if (const int code = running.requester->post(0, request);
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        if (!running.driver.send_signal(SIGKILL) ||
            !running.driver.wait_for_ending(WAIT_LIMIT).has_value()) {
            return ::testing::AssertionFailure() << "did not end on SIGKILL";
        }
        return ::testing::AssertionSuccess();
    }

    // The next result is request `request_id`'s, with `status` and
    // `protocol_error`.
    static ::testing::AssertionResult next_is(Requester& requester,
                                              std::uint64_t request_id,
                                              std::uint8_t status,
                                              std::int32_t protocol_error) {
        const std::optional<scada_write_result> result = requester.result(0);
        if (!result.has_value()) {
            return ::testing::AssertionFailure()
                   << "no result for request " << request_id
                   << " (expected status " << int{status} << ", protocol_error "
                   << protocol_error << ")";
        }
        if (result->request_id != request_id || result->status != status ||
            result->protocol_error != protocol_error) {
            return ::testing::AssertionFailure()
                   << "request " << result->request_id << ": status "
                   << int{result->status} << ", protocol_error "
                   << result->protocol_error;
        }
        return ::testing::AssertionSuccess();
    }

    // Releases the held answers `first` to `last` (`held N` lines), each
    // once the simulator holds it.
    static ::testing::AssertionResult released(ChildProcess& sim,
                                               std::size_t first,
                                               std::size_t last) {
        for (std::size_t held = first; held <= last; ++held) {
            if (!says(sim, "held " + std::to_string(held)) ||
                !sim.send_signal(SIGUSR1)) {
                return ::testing::AssertionFailure() << sim.out();
            }
        }
        return ::testing::AssertionSuccess();
    }

    // After the restart: `queued`, left in the queue, is answered ABORTED
    // by the library at the attach; a new write of 70, request `next`, is
    // executed (its answers held as `held` lines `first` to `last`, and
    // released) and answered OK; nothing else is answered, the requests
    // the killed driver took included; and d1.v reads 70.
    ::testing::AssertionResult only_the_new_request_executed(
        Running& running, std::uint64_t queued, std::uint64_t next,
        std::size_t first, std::size_t last) {
        Requester& requester = *running.requester;
        if (const ::testing::AssertionResult aborted =
                next_is(requester, queued, SCADA_RESULT_ABORTED, 0);
            !aborted) {
            return aborted;
        }
        if (const int code =
                requester.post(0, direct(requester.handle("d1.v"), NEW_VALUE));
            code != SCADA_OK) {
            return ::testing::AssertionFailure() << "post refused: " << code;
        }
        if (const ::testing::AssertionResult answered =
                released(running.sim, first, last);
            !answered) {
            return answered;
        }
        if (const ::testing::AssertionResult done =
                next_is(requester, next, SCADA_RESULT_OK, 0);
            !done) {
            return done;
        }
        if (!nothing_more(requester)) {
            return ::testing::AssertionFailure() << "a result more";
        }
        if (!eventually(handle("d1.v"), [](const scada_value& value) {
                return std::bit_cast<std::int64_t>(value.value) == NEW_VALUE;
            })) {
            return ::testing::AssertionFailure() << "d1.v is not 70";
        }
        return ::testing::AssertionSuccess();
    }

    // The driver is started again; only_the_new_request_executed holds,
    // the device saw `writes` writes in all, and the driver stops cleanly.
    ::testing::AssertionResult after_the_restart(
        Running& running, std::uint64_t queued, std::uint64_t next,
        std::size_t first, std::size_t last, std::size_t writes) {
        // Under load the restart can outlast the requester's heartbeat
        // timeout: judged down, its queued request would be dropped and
        // the ABORTED answer lost (the systems review of PR 283).
        std::optional<ChildProcess> again = [this, &running] {
            const KeepBeating beating(*running.requester);
            return restarted();
        }();
        if (!again.has_value()) {
            return ::testing::AssertionFailure()
                   << "the driver did not run again";
        }
        if (const ::testing::AssertionResult only =
                only_the_new_request_executed(running, queued, next, first,
                                              last);
            !only) {
            return ::testing::AssertionFailure() << only.message() << "\n"
                                                 << again->err();
        }
        if (const ::testing::AssertionResult count = wrote(running.sim, writes);
            !count) {
            return count;
        }
        if (const ::testing::AssertionResult stopped = stops_cleanly(*again);
            !stopped) {
            return ::testing::AssertionFailure() << stopped.message() << "\n"
                                                 << again->err();
        }
        // Counted again once the driver has ended, so that a duplicate
        // sent late is not missed.
        return wrote(running.sim, writes);
    }
};

TEST_F(KilledWithRequests, ARequestTakenByAKilledDriverIsNeverExecutedTwice) {
    // A is sent and executed, its answer held; B and C are taken and
    // admitted behind it, not sent; D is posted while the driver is
    // stopped, and stays in the queue. The driver is killed. Started
    // again, it is never offered A, B or C: none is sent again or
    // answered. D is answered ABORTED at the attach and not sent; a new
    // request E is executed. The device saw two writes: A's and E's.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    ASSERT_TRUE(held_write(*running, target));  // A, request 0
    // B and C, and the refusal that says they were admitted: 1 to 3.
    ASSERT_TRUE(
        admitted(requester, {direct(target, 51), direct(target, 52)}, target));
    ASSERT_TRUE(killed_after_posting(*running, direct(target, 53)));  // D, 4
    EXPECT_TRUE(after_the_restart(*running, id_of(4), id_of(5), 2, 2, 2));
}

TEST_F(KilledWithRequests, AListCutByAKillIsNotResumedAfterTheRestart) {
    // A is a list of two writes: its first step is sent and executed, its
    // answer held, when the driver is killed. The second step is never
    // sent, by the dead driver or by the next one. D, left in the queue,
    // is answered ABORTED, and only the new request E, a list of two too,
    // is executed: three writes in all.
    std::optional<Running> running =
        run({"--write-list", "2"}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    const Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    ASSERT_TRUE(held_write(*running, target));                        // A, 0
    ASSERT_TRUE(killed_after_posting(*running, direct(target, 53)));  // D, 1
    EXPECT_TRUE(after_the_restart(*running, id_of(1), id_of(2), 2, 3, 3));
}

TEST_F(Commands, ADeviceRefusalIsRejectedWithItsReasonAndCodeOnce) {
    // 8.8, the committee's MUST 3 on PR 214 (D-180): the device refuses
    // the write with code 20, a reason of 8.8 a device can give
    // (REJECTED_INTERLOCK). The result carries it packed, the reason above
    // the device's raw code; the write was sent once and not retried, and
    // the next is executed.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--refuse-write", "1", "20"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    EXPECT_TRUE(answered(requester, direct(target, 50), SCADA_RESULT_REJECTED,
                         REJECTED_INTERLOCK | 20));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(answered(requester, direct(target, 51), SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(running->sim, 2U), 2U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, ADeviceCodeOfNoReasonIsADeviceFaultWithTheCode) {
    // 8.8 (D-180): code 300 is none of the reasons a device can give:
    // DEVICE_ERROR DEVICE_FAULT, the code below it; sent once.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--refuse-write", "1", "300"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.v"), 50),
                         SCADA_RESULT_DEVICE_ERROR, DEVICE_FAULT | 300));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, ABusyDeviceIsRejectedBusyAndNotRetried) {
    // 8.8, MUST 3: the device answers the write busy, not executed:
    // REJECTED BUSY, sent once and not retried; the next is executed.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--busy-write", "1"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    EXPECT_TRUE(answered(requester, direct(target, 50), SCADA_RESULT_REJECTED,
                         BUSY | BUSY_CODE));
    EXPECT_EQ(writes(running->sim, 1U), 1U) << running->sim.out();
    EXPECT_TRUE(answered(requester, direct(target, 51), SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(running->sim, 2U), 2U) << running->sim.out();
    EXPECT_TRUE(stops_cleanly(running->driver)) << running->driver.err();
}

TEST_F(Commands, AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt) {
    // Conformance test 41 (7.3), MUST 3: the write to d1 is not answered;
    // an order for d2, on the same connection, is queued behind it. The
    // write times out (TIMEOUT NO_RESPONSE), the stream is reset and
    // opened again, and d2's order is executed exactly once after the
    // reconnect, OK: two writes in all, the second after the reset.
    with_second_device();
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ASSERT_TRUE(held_write(*running, requester.handle("d1.v")));
    ASSERT_EQ(requester.post(0, direct(requester.handle("d2.v"), 60)),
              SCADA_OK);
    EXPECT_TRUE(timed_out_then_ok(requester));
    EXPECT_TRUE(second_write_after_reset(running->sim));
    EXPECT_TRUE(eventually(handle("d2.v"), [](const scada_value& value) {
        return std::bit_cast<std::int64_t>(value.value) == 60;
    }));
    EXPECT_TRUE(stops_cleanly(running->driver));
}

TEST_F(Commands, AtTheStopOnlyTheNextStepOfAListStartedIsSent) {
    // DI 10, the committee's MUST 5 on PR 214 (D-181): a list of two
    // writes to d1, whose writes are 1 s apart (`min_write_interval`), and
    // d2 polled every 200 ms. The stop comes while the first write is
    // held. After its answer, the one request the driver sends is the
    // list's second write: no read of d2 or d1 while the list waits
    // between its steps, nothing after it. The list is answered OK.
    with_second_device();
    std::optional<Running> running =
        run({"--write-list", "2"}, {}, RESULTS, "1000", {"--hold-writes", "1"},
            {"--timeout-ms", "1500", "--write-interval-ms", "1000"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    ChildProcess& sim = running->sim;
    // The worker is told to stop before the record.
    ASSERT_TRUE(held_write(*running, running->requester->handle("d1.v")) &&
                told_to_stop(running->driver));
    ASSERT_TRUE(only_next_step_sent(sim));
    const std::size_t sent = count_of(sim.out(), "request ");
    EXPECT_TRUE(ended_cleanly(running->driver));
    EXPECT_EQ(count_of(sim.out(), "request "), sent) << sim.out();
    EXPECT_TRUE(answers(*running->requester, 1, 1, 0));
}

TEST_F(Commands, TheStopWaitsForAResultHeldForRoomUntilItsExpiry) {
    // D-181 step (d), the committee's SHOULD 9 on PR 214: a result queue
    // of one record, which a refusal fills and the requester never
    // empties. A, taken after the refusal, is sent and its answer held;
    // the driver is stopped and A's answer released. Its result, refused
    // full, is posted again until A's expiry, 3 s after its post: only
    // then does the stop end, cleanly, with A's result counted in
    // answers_dropped. A stop that did not wait would end at once.
    std::optional<Running> running = run(
        {}, {}, 1, "1000", {"--hold-writes", "1"}, {"--timeout-ms", "1500"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    constexpr std::chrono::milliseconds LIFETIME{3000};
    const auto before = std::chrono::steady_clock::now();
    // A, taken after the refusal, whose result is in the queue then.
    ASSERT_TRUE(requester.post(0, direct(target, ABOVE_MAX)) == SCADA_OK &&
                requester.post(0, direct(target, 50), LIFETIME) == SCADA_OK &&
                says(running->sim, "held 1"));
    ASSERT_TRUE(stop_then_release(*running));
    EXPECT_TRUE(ended_cleanly(running->driver));
    EXPECT_GE(std::chrono::steady_clock::now() - before, LIFETIME);
    EXPECT_TRUE(
        eventually(handle("sys.proc.drv-test.answers_dropped"),
                   [](const scada_value& value) { return value.value == 1; }));
    EXPECT_TRUE(wrote(running->sim, 1));
}

TEST_F(Commands, AReadNowIsAnsweredOkAndWritesNothing) {
    // 8.14 (D-183): the point is read by one request and the READ_NOW is
    // answered OK; nothing is written to the device. A tag that is no
    // point of the driver is refused at check 2.
    std::optional<Running> running = run({});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    // The polls of 1 s left alone: the READ_NOW's request comes now.
    (void)says(running->sim, "request ");
    const std::size_t before = count_of(running->sim.out(), "request ");
    EXPECT_TRUE(answered(requester, read_now(requester.handle("d1.v")),
                         SCADA_RESULT_OK, 0));
    EXPECT_TRUE(running->sim.wait_for_output(
        [before](std::string_view out) {
            return count_of(out, "request ") > before;
        },
        WAIT_LIMIT));
    EXPECT_TRUE(answered(requester, read_now(requester.handle("out1.mode")),
                         SCADA_RESULT_REJECTED, UNKNOWN_TARGET));
    EXPECT_TRUE(wrote(running->sim, 0));
    EXPECT_TRUE(stops_cleanly(running->driver));
}

TEST_F(Commands, AReadNowRecoversADemotedDeviceBeforeItsBackOff) {
    // 8.14 (R-12, D-183): unit 1 answers twice, then twelve requests go
    // unanswered: after nine the run of time-outs resets the connection,
    // and three more polls with their retries demote d1, whose back-off is
    // 10 s. It answers again: a READ_NOW sent at once as a probe is
    // answered OK and recovers it.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--silent-between", "1", "2", "12"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    ASSERT_TRUE(d1_is(DEMOTED)) << running->driver.err();
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, read_now(requester.handle("d1.v")),
                         SCADA_RESULT_OK, 0));
    EXPECT_TRUE(d1_is(RUNNING));
    EXPECT_TRUE(stops_cleanly(running->driver));
}

TEST_F(Commands, OneReadNowProbeOfADemotedDeviceIn10Seconds) {
    // 8.14: unit 1 stays silent once demoted. The first READ_NOW probes it
    // and times out; the next, within 10 s, is BUSY with nothing sent.
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--silent-between", "1", "2", "100000"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    ASSERT_TRUE(d1_is(DEMOTED)) << running->driver.err();
    Requester& requester = *running->requester;
    const std::uint32_t target = requester.handle("d1.v");
    EXPECT_TRUE(answered(requester, read_now(target), SCADA_RESULT_TIMEOUT,
                         NO_RESPONSE));
    const std::size_t before = count_of(running->sim.out(), "request ");
    EXPECT_TRUE(
        answered(requester, read_now(target), SCADA_RESULT_REJECTED, BUSY));
    EXPECT_EQ(count_of(running->sim.out(), "request "), before);
    EXPECT_TRUE(stops_cleanly(running->driver));
}

TEST_F(Commands, AReadNowProbeOfASwappedDeviceFindsTheMismatchAtOnce) {
    // PR 219 B1 (D-147): d1's identity is v reading 5. Unit 1 answers
    // twice, falls silent until d1 is demoted, and comes back with 6, as
    // another device would. A READ_NOW probe recovers it: the check runs
    // at once, d1 is MISMATCH within a second, and 6 is never published.
    with_identity();
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000",
            {"--silent-between", "1", "2", "12", "--set-after", "1", "0", "0",
             "6", "14"},
            {"--identify-equals", "0", "5"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    ASSERT_TRUE(d1_is(DEMOTED)) << running->driver.err();
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, read_now(requester.handle("d1.v")),
                         SCADA_RESULT_OK, 0));
    EXPECT_TRUE(mismatched_keeping(5)) << running->driver.err();
    EXPECT_TRUE(stops_cleanly(running->driver));
}

// The time of the first `request T 1 FIRST` line at or after `from` in
// the simulator's output, and where it ends; -1 when there is none.
std::pair<std::int64_t, std::size_t> request_at(const std::string& out,
                                                std::uint32_t first,
                                                std::size_t from = 0) {
    const std::string tail = " 1 " + std::to_string(first) + "\n";
    for (std::size_t at = out.find("request ", from); at != std::string::npos;
         at = out.find("request ", at + 1)) {
        const std::size_t end = out.find('\n', at);
        if (end == std::string::npos) {
            break;
        }
        const std::string line = out.substr(at, end + 1 - at);
        if (line.size() > tail.size() &&
            line.compare(line.size() - tail.size(), tail.size(), tail) == 0) {
            return {std::stoll(line.substr(std::string("request ").size())),
                    end};
        }
    }
    return {-1, std::string::npos};
}

// The first read of register 20 after `from` in the simulator's output
// came at least `low` and less than `high` ns after the write of register
// 10.
::testing::AssertionResult read_back_between(const std::string& out,
                                             std::size_t from, std::int64_t low,
                                             std::int64_t high) {
    const std::int64_t written = request_at(out, 10).first;
    const std::int64_t read = request_at(out, 20, from).first;
    if (written < 0 || read < 0 || read - written < low ||
        read - written >= high) {
        return ::testing::AssertionFailure()
               << "written " << written << ", read " << read << ": " << out;
    }
    return ::testing::AssertionSuccess();
}

TEST_F(Commands, AWriteOnlyTargetShowsTheValueWrittenUncertain) {
    // 8.10 (D-183): d1.w is write-only, never polled. After the OK its tag
    // holds the value written, UNCERTAIN with LOCAL_TIME: never GOOD.
    with_points({"w"});
    std::optional<Running> running =
        run({"--wo"}, {}, RESULTS, "1000", {}, {"--point", "w", "10", "0"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.w"), 42),
                         SCADA_RESULT_OK, 0));
    EXPECT_TRUE(eventually(handle("d1.w"), [](const scada_value& value) {
        return std::bit_cast<std::int64_t>(value.value) == 42 &&
               value.quality == SCADA_QUALITY_UNCERTAIN &&
               (value.quality_flags & SCADA_FLAG_LOCAL_TIME) != 0;
    }));
    // The simulator says `request` for writes too: register 10's one
    // request is the write. Read before #281's change to the harness, the
    // output was a copy taken before the write's line came, so the old
    // check, no request at all, held for the wrong reason.
    const std::string out = running->sim.out();
    const std::pair<std::int64_t, std::size_t> write = request_at(out, 10);
    EXPECT_NE(write.first, -1) << out;
    EXPECT_EQ(request_at(out, 10, write.second).first, -1)
        << "a wo point is never read: " << out;
    EXPECT_TRUE(stops_cleanly(running->driver));
}

// The first request to register `first` after `from` in the simulator's
// output is a write: its `write N` line follows it.
::testing::AssertionResult next_request_is_a_write(const std::string& out,
                                                   std::uint32_t first,
                                                   std::size_t from) {
    const std::size_t next = request_at(out, first, from).second;
    if (next == std::string::npos) {
        return ::testing::AssertionFailure() << "no request: " << out;
    }
    if (out.compare(next + 1, std::string_view("write ").size(), "write ") !=
        0) {
        return ::testing::AssertionFailure()
               << "the next request is not a write: " << out;
    }
    return ::testing::AssertionSuccess();
}

TEST_F(Commands, AWholeWordCommandReadsNothingBeforeItsOneWrite) {
    // DI conformance test 26: out1 is a double command on the whole of
    // register 30 (no bit; the test tool writes 1 for on, 8.3), polled every
    // 10 s. After its first poll the command is posted: the next request to
    // register 30 is its write, with no read before it (no read-modify-
    // write), and it is the only write.
    with_points({"c"});
    with_output_kind({"double"});
    std::optional<Running> running =
        run({}, {}, RESULTS, "1000", {"--set", "1", "0", "30", "0"},
            {"--point", "c", "30", "2"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ChildProcess& sim = running->sim;
    ASSERT_TRUE(sim.wait_for_output(
        [](std::string_view out) {
            return request_at(std::string(out), 30).first >= 0;
        },
        WAIT_LIMIT))
        << sim.out();
    const std::size_t polled = request_at(sim.out(), 30).second;
    constexpr std::int64_t CLOSE = 2;  // DOUBLE on (8.3)
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.c"), CLOSE),
                         SCADA_RESULT_OK, 0))
        << running->driver.err();
    EXPECT_EQ(writes(sim, 1U), 1U) << sim.out();
    EXPECT_TRUE(next_request_is_a_write(sim.out(), 30, polled));
    EXPECT_TRUE(stops_cleanly(running->driver));
    EXPECT_EQ(count_of(sim.out(), "write "), 1U) << sim.out();
}

TEST_F(Commands, TheFeedbackIsReadBackSettleAfterTheWrite) {
    // 8.10 (D-183): d1.f, in the 10 s group, is the feedback of the output
    // on d1.w; it is read once 300 ms after the write's OK, before its next
    // poll.
    with_points({"f", "w"});
    std::optional<Running> running =
        run({"--wo", "--feedback", "1", "--settle-ms", "300"}, {}, RESULTS,
            "1000", {"--set", "1", "0", "20", "7"},
            {"--point", "f", "20", "2", "--point", "w", "10", "0"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ASSERT_TRUE(says(running->sim, "request "));
    const std::size_t polled = request_at(running->sim.out(), 20).second;
    ASSERT_NE(polled, std::string::npos) << running->sim.out();  // its poll
    EXPECT_TRUE(answered(requester, direct(requester.handle("d1.w"), 42),
                         SCADA_RESULT_OK, 0));
    EXPECT_TRUE(running->sim.wait_for_output(
        [polled](std::string_view out) {
            return request_at(std::string(out), 20, polled).first >= 0;
        },
        WAIT_LIMIT));
    EXPECT_TRUE(read_back_between(running->sim.out(), polled, 300'000'000,
                                  5'000'000'000));  // not the next poll
    EXPECT_TRUE(stops_cleanly(running->driver));
}

TEST_F(Commands, ASelectThenItsOperateWritesOnce) {
    // 8.6, the gateway select: the SELECT is answered OK with nothing
    // sent; its OPERATE writes as a DIRECT would, once, and ends it.
    std::optional<Selected> made = run_selected({"--sbo"});
    if (!made.has_value()) {
        FAIL() << "no simulator, driver, requester or selection";
    }
    Requester& requester = *made->running.requester;
    const scada_write_request named =
        operate(made->target, 42, made->selection);
    EXPECT_EQ(writes(made->running.sim, 0U), 0U);
    EXPECT_TRUE(answered(requester, named, SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(made->running.sim, 1U), 1U);
    EXPECT_TRUE(
        answered(requester, named, SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_EQ(writes(made->running.sim, 1U), 1U) << made->running.sim.out();
    EXPECT_TRUE(stops_cleanly(made->running.driver));
}

TEST_F(Commands, TheFirstRequestOfQueueZeroIsASelectThatCanBeOperated) {
    // Issue #228 (D-200): the SELECT is the first request of queue 0, whose
    // id was 0 in layout version 1, and no OPERATE could name it.
    std::optional<Selected> made = run_selected({"--sbo"});
    if (!made.has_value()) {
        FAIL() << "no simulator, driver, requester or selection";
    }
    EXPECT_EQ(made->selection, FIRST_ID_OF_QUEUE_ZERO);
    EXPECT_TRUE(answered(*made->running.requester,
                         operate(made->target, 42, made->selection),
                         SCADA_RESULT_OK, 0));
    EXPECT_EQ(writes(made->running.sim, 1U), 1U) << made->running.sim.out();
    EXPECT_TRUE(stops_cleanly(made->running.driver));
}

TEST_F(Commands, ASelectionEndsAtItsTimeoutAndTheEndIsLogged) {
    // Rule 5: the driver times it; Q6: one INFO record, without the user.
    std::optional<Selected> made =
        run_selected({"--sbo", "--select-timeout-ms", "1000"});
    if (!made.has_value()) {
        FAIL() << "no simulator, driver, requester or selection";
    }
    EXPECT_TRUE(logs(
        made->running.driver,
        R"(MESSAGE_ID="driver-selection-ended" OUTPUT="out1" REASON="timeout")"));
    EXPECT_TRUE(answered(*made->running.requester,
                         operate(made->target, 42, made->selection),
                         SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_EQ(writes(made->running.sim, 0U), 0U) << made->running.sim.out();
    EXPECT_TRUE(stops_cleanly(made->running.driver));
}

TEST_F(Commands, AChangeOfTheModeTagEndsTheSelection) {
    // Q4: the mode tag changed and back to MANUAL: its change count moved,
    // so the OPERATE names no selection, and nothing is written.
    std::optional<Selected> made = run_selected({"--sbo"});
    if (!made.has_value()) {
        FAIL() << "no simulator, driver, requester or selection";
    }
    Requester& requester = *made->running.requester;
    ASSERT_TRUE(requester.write_int("out1.mode", AUTO));
    ASSERT_TRUE(requester.write_int("out1.mode", MANUAL));
    EXPECT_TRUE(answered(requester, operate(made->target, 42, made->selection),
                         SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(
        logs(made->running.driver, R"(OUTPUT="out1" REASON="mode change")"));
    EXPECT_EQ(writes(made->running.sim, 0U), 0U) << made->running.sim.out();
    EXPECT_TRUE(stops_cleanly(made->running.driver));
}

TEST_F(Commands, ADriverRestartEndsASelection) {
    // DI conformance test 22, 8.6 rule 3: a selection lives in the driver
    // that made it. After a restart its OPERATE names no selection:
    // NOT_SELECTED, and nothing is written.
    std::optional<Selected> made = run_selected({"--sbo"});
    if (!made.has_value()) {
        FAIL() << "no simulator, driver, requester or selection";
    }
    Requester& requester = *made->running.requester;
    ASSERT_TRUE(stops_cleanly(made->running.driver));
    std::optional<ChildProcess> again = [this, &requester] {
        // The requester stays alive across the restart (the review of
        // PR 283).
        const KeepBeating beating(requester);
        return restarted();
    }();
    if (!again.has_value()) {
        FAIL() << "the driver did not run again";
    }
    EXPECT_TRUE(answered(requester, operate(made->target, 42, made->selection),
                         SCADA_RESULT_REJECTED, NOT_SELECTED))
        << again->err();
    EXPECT_TRUE(stops_cleanly(*again)) << again->err();
    EXPECT_EQ(count_of(made->running.sim.out(), "write "), 0U)
        << made->running.sim.out();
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

TEST_F(Commands, Check11AQueuedAutoOrderWhosePanelWentLocalSendsNothing) {
    // R-21 (8.2 check 11; D-233): A, an AUTO write, is sent and its answer
    // held (a write time-out of 5 s keeps it in flight until released); B, an
    // AUTO write, is admitted behind it while the panel is remote. The panel
    // goes local, and A's answer is released: B is NOT_AUTHORISED
    // LOCAL_AUTHORITY at its first byte, and the device saw A's write only.
    std::optional<Running> running =
        run({"--local-panel", "area.panel"}, {}, RESULTS, "1000",
            {"--hold-writes", "1"}, {"--timeout-ms", "5000"});
    if (!running.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    ASSERT_TRUE(
        auto_held_and_queued(*running, running->requester->handle("d1.v")));
    EXPECT_TRUE(refused_once_the_panel_is_local(*running));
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

// A stall of one channel while the other's worker runs on (2.6, DI 10;
// the committee's MUST 1 on PR 214, D-181): line2's write A2 is sent and
// its answer held, B2 queued behind it (a refusal after it says it was
// admitted); line1 hangs with orders in flight and stalls. The command
// thread stops first: B2 and line1's orders are answered ABORTED
// NOT_STARTED, once each. A2's answer is released after the stall: line2
// completes it, but nothing is posted for it any more, and B2, claimed by
// the stop, is never sent: one write on line2.
TEST_F(Commands, AStallSendsNoOrderTheStopClaimedOnAnotherChannel) {
    // A2's time-out is 10 s: it waits past the stall.
    with_second_channel({"--hold-writes", "2"}, "10000");
    std::optional<Running> running = run({}, hangs_holding(), RESULTS, "2000");
    if (!running.has_value() || !running->sim2.has_value()) {
        FAIL() << "no simulator, driver or requester";
    }
    Requester& requester = *running->requester;
    ChildProcess& sim2 = *running->sim2;
    const std::uint32_t target = requester.handle("d2.v");
    ASSERT_TRUE(held_write(requester, sim2, target) &&
                admitted(requester, {direct(target, 51)}, target));
    // line1 hangs with orders in flight and stalls; then A2's answer.
    const bool stalled =
        hold_orders(*running, requester.handle("d1.v")).has_value() &&
        logs(running->driver, R"(MESSAGE_ID="driver-stall")");
    ASSERT_TRUE(stalled && sim2.send_signal(SIGUSR1));
    EXPECT_TRUE(ends_with(running->driver, EXIT_STALL));
    EXPECT_TRUE(answers(requester, HELD + 1, 0, HELD + 1));
    EXPECT_TRUE(wrote(sim2, 1));
}

}  // namespace
}  // namespace scada::test::driver_it
