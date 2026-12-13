// The write rows of the Modbus conformance index (driver interface 15:
// 24, 25, 36, 41 and 46; #105, slice f-3a): scada-drv-modbus writes
// against scada-modbus-sim, whose faults make the device time out, close
// the connection, or answer as a gateway would.

#include "driver_fixture.h"
#include "drv_modbus_fixture.h"
#include "drv_modbus_writes.h"
#include "requester.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

// What the simulator holds at unit 2, holding register 1.
constexpr std::int64_t UNIT_2_VALUE = 7;
// The device state RUNNING (DI 3.5).
constexpr std::int64_t RUNNING = 3;
// A value written, and another for the order queued behind it.
constexpr std::uint64_t WRITTEN = 77;
constexpr std::uint64_t QUEUED = 55;
// A write that times out within half a second.
constexpr std::string_view WRITE_TIMES_OUT = "        write_timeout: 500ms\n";

// d2's identity check (CS 4.8): holding 100 reads IDENTITY.
constexpr std::int64_t IDENTITY = 9;
constexpr int IDENTITY_REGISTER = 100;

// Channel c1 at `port`, reconnecting within 100 to 400 ms: devices d1
// (unit 1) and d2 (unit 2), each `device_keys`, each with p (holding 1)
// and level (holding 2, written), d2 with an identity check of holding
// 100, and the direct setpoints out1 on d1.level and out2 on d2.level.
std::string two_outputs(std::uint16_t port, std::string_view device_keys) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, host: 127.0.0.1, port: " +
        std::to_string(port) +
        ", reconnect: { min: 100ms, max: 400ms } }\n"
        "    devices:\n";
    for (const std::string unit : {"1", "2"}) {
        text += "      - name: d";
        text += unit;
        text += "\n        unit_id: ";
        text += unit;
        text += "\n";
        text += device_keys;
        if (unit == "2") {
            text +=
                "        identify: [ { address: { table: holding, register: " +
                std::to_string(IDENTITY_REGISTER) +
                ", type: uint16 }, equals: " + std::to_string(IDENTITY) +
                " } ]\n";
        }
        text +=
            "        points:\n"
            "          - { name: p, address: { table: holding, "
            "register: 1, type: uint16 } }\n"
            "          - { name: level, access: rw, storage: volatile, "
            "address: { table: holding, register: 2, type: uint16 } }\n";
    }
    text +=
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d1.level, no_feedback: true }\n"
        "  - { name: out2, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d2.level, no_feedback: true }\n";
    return text;
}

// The simulator's `closed` lines of listener gw whose reason is `why`.
std::size_t closes_for(const std::string& out, std::string_view why) {
    std::size_t count = 0;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        std::string client;
        std::string reason;
        if (words >> kind >> time >> name >> client >> reason &&
            kind == "closed" && name == "gw" && reason == why) {
            ++count;
        }
    }
    return count;
}

// The simulator took a second connection on gw, and read unit `unit`'s
// register 1 on it.
bool read_again_on_a_second_connection(std::string_view out, int unit) {
    std::istringstream lines{std::string(out)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        int client = 0;
        int request_unit = 0;
        int function = 0;
        int address = 0;
        if (words >> kind >> time >> name >> client >> request_unit >>
                function >> address &&
            kind == "request" && name == "gw" && client >= 2 &&
            request_unit == unit && function == 3 && address == 1) {
            return true;
        }
    }
    return false;
}

// The connection (client) on which the simulator read unit `unit`'s first
// write request; 0 when it read none.
int write_connection(const std::string& out, int unit) {
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        int client = 0;
        int request_unit = 0;
        int function = 0;
        if (words >> kind >> time >> name >> client >> request_unit >>
                function &&
            kind == "request" && request_unit == unit &&
            std::ranges::find(WRITE_FUNCTIONS, function) !=
                WRITE_FUNCTIONS.end()) {
            return client;
        }
    }
    return 0;
}

// `result` is `status` with the reason `reason` in its upper half (DI 9.4).
::testing::AssertionResult ended(
    const std::optional<scada_write_result>& result, std::uint8_t status,
    std::int32_t reason) {
    constexpr int REASON_SHIFT = 16;
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != status ||
        result->protocol_error >> REASON_SHIFT != reason) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

class ModbusWrites : public ModbusProcess {
protected:
    // The tree two_outputs() with `device_keys` active against the
    // simulator (unit 2's register 1 UNIT_2_VALUE), out1 and out2 MANUAL,
    // the driver started, and d1.p and d2.p read GOOD. False (with a
    // failure) when any of it did not happen.
    bool start_writing(std::string_view device_keys) {
        with_requester(
            {.sources = {"cmd"},
             .tags = {{"out1.mode", "int64"}, {"out2.mode", "int64"}}});
        start_tagd({{.name = "c1",
                     .tags = {"d1.p", "d1.level", "d2.p", "d2.level"},
                     .identified = {"d2"}}});
        const std::vector<std::uint16_t> ports = start_listeners(
            {"gw"}, "device gw 2\nset gw 2 holding 1 " +
                        std::to_string(UNIT_2_VALUE) + " 0\nset gw 2 holding " +
                        std::to_string(IDENTITY_REGISTER) + " " +
                        std::to_string(IDENTITY) + "\n");
        if (ports.empty()) {
            ADD_FAILURE() << "no simulator";
            return false;
        }
        activate(two_outputs(ports.front(), device_keys), {"cmd"});
        requester_ = Requester::attach(base().string(), {"cmd"}, "modbus");
        if (requester_ == nullptr ||
            !requester_->write_int("out1.mode", MANUAL) ||
            !requester_->write_int("out2.mode", MANUAL)) {
            ADD_FAILURE() << "no requester";
            return false;
        }
        std::optional<ChildProcess> started =
            start_driver({"--store", store().string()});
        if (!started.has_value()) {
            ADD_FAILURE() << "no driver";
            return false;
        }
        driver_.emplace(std::move(*started));
        observe();
        if (!reads("d1.p", SIM_VALUE) || !reads("d2.p", UNIT_2_VALUE)) {
            ADD_FAILURE() << "no reads: " << driver_->err();
            return false;
        }
        return true;
    }

    // `name` reads `value` GOOD.
    bool reads(const std::string& name, std::int64_t value) {
        return eventually(handle(name), [value](const scada_value& read) {
            return good_with(read, value);
        });
    }

    // The integer tag `name` holds `value`.
    bool holds_int(const std::string& name, std::int64_t value) {
        return eventually(handle(name), [value](const scada_value& read) {
            return std::bit_cast<std::int64_t>(read.value) == value;
        });
    }

    // Every change of the observed owner since the last drain(), up to
    // now: each change of the ring, not only the last value (test 36).
    std::vector<scada_change> changes_since_drain() {
        timespec now{};
        ::clock_gettime(CLOCK_MONOTONIC, &now);
        constexpr std::int64_t NS_PER_S = 1'000'000'000;
        const std::int64_t until = (now.tv_sec * NS_PER_S) + now.tv_nsec;
        std::vector<scada_change> changes;
        for (std::optional<scada_change> change =
                 next_change(std::chrono::milliseconds{1});
             change.has_value() && change->update_mono_ns <= until;
             change = next_change(std::chrono::milliseconds{1})) {
            changes.push_back(*change);
        }
        return changes;
    }

    // Whether any of `changes` stored `name` with a quality other than GOOD
    // or, when `value` is given, another value.
    bool left(const std::vector<scada_change>& changes, const std::string& name,
              std::optional<std::int64_t> value = std::nullopt) {
        const std::uint32_t tag = handle(name);
        return std::ranges::any_of(
            changes, [tag, value](const scada_change& change) {
                return change.handle == tag &&
                       (change.quality != SCADA_QUALITY_GOOD ||
                        (value.has_value() &&
                         std::bit_cast<std::int64_t>(change.value) != *value));
            });
    }

    // A DIRECT of `value` to `target` by an operator, and its result.
    std::optional<scada_write_result> direct(const std::string& target,
                                             std::uint64_t value) {
        return post_and_answer(
            *requester_,
            request_of(requester_->handle(target), SCADA_OP_DIRECT, value));
    }

    // The driver logged that it closed c1 for `reason`.
    ::testing::AssertionResult closed_for(std::string_view reason) {
        if (!driver_.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        return logs(*driver_, R"(MESSAGE_ID="driver-connection-closed" )"
                              R"(CHANNEL="c1" REASON=")" +
                                  std::string(reason) + "\"");
    }

    // The driver stops cleanly; nothing can be sent after.
    ::testing::AssertionResult stops() {
        if (!driver_.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        return stops_cleanly(*driver_);
    }

    // The requester start_writing() attached.
    Requester& requester() { return *requester_; }

private:
    std::unique_ptr<Requester> requester_;
    std::optional<ChildProcess> driver_;
};

// Whether the simulator read d2's identity register on a second
// connection.
bool identity_read_again(const std::string& out) {
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        int client = 0;
        int unit = 0;
        int function = 0;
        int address = 0;
        if (words >> kind >> time >> name >> client >> unit >> function >>
                address &&
            kind == "request" && client >= 2 && unit == 2 &&
            address == IDENTITY_REGISTER) {
            return true;
        }
    }
    return false;
}

// Test 24 (7.3, 8.8): the simulator never answers d1's write. The write
// times out after 500 ms: the driver closes the connection abortively
// (the simulator reads a reset, "error", not an orderly close), the
// DIRECT is TIMEOUT NO_RESPONSE, the connection is reopened and d1 is read
// on it, and the write was sent once. Test 36: d2, on the same connection,
// keeps RUNNING and its value in every change stored meanwhile, counts no
// error or time-out, and is not identity-checked again.
TEST_F(ModbusWrites, AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    drain();
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    // A write that may still arrive closes the stream (7.3): "partial
    // frame", as for a write cut off mid-frame.
    EXPECT_TRUE(closed_for("partial frame"));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return closes_for(std::string(out), "error") == 1U &&
               read_again_on_a_second_connection(out, 1);
    })) << sim_out();
    EXPECT_TRUE(read_again_on_a_second_connection(sim_out(), 2));
    EXPECT_TRUE(holds_int("sys.dev.d2.state", RUNNING));
    EXPECT_TRUE(holds_int("sys.dev.d2.errors", 0));
    EXPECT_TRUE(holds_int("sys.dev.d2.timeouts", 0));
    EXPECT_TRUE(reads("d2.p", UNIT_2_VALUE));
    // Every change stored since the fault: d2.p never left GOOD and d2's
    // state never left RUNNING, not only their last values.
    const std::vector<scada_change> changes = changes_since_drain();
    EXPECT_FALSE(left(changes, "d2.p"));
    EXPECT_FALSE(left(changes, "sys.dev.d2.state", RUNNING));
    // d2 kept its identity: no identity read of it on the new connection.
    EXPECT_FALSE(identity_read_again(sim_out())) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 25 (7.3, 8.8): the simulator closes the connection when d1's write
// arrives. The DIRECT is TIMEOUT NO_RESPONSE, the driver reconnects and
// reads d1 again, and nothing is sent again after the reconnect.
TEST_F(ModbusWrites, AConnectionLostDuringAWriteIsNoResponseAndNotResent) {
    ASSERT_TRUE(start_writing({}));
    ASSERT_EQ(sim("fault gw 1 close function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return read_again_on_a_second_connection(out, 1);
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 41 (7.3): d1's write times out while d2's order waits behind it in
// the worker's inbox (the worker's blocking wait carries the timed-out
// write through its close before it takes another order). After the reset and
// the reconnect, d2's order is written exactly once and answered OK; d1's is
// not sent again.
TEST_F(ModbusWrites, AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    // d2's order is posted once d1's write is on the wire, so that it
    // waits behind it in the worker's inbox.
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.level"),
                                             SCADA_OP_DIRECT, WRITTEN)),
              SCADA_OK);
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return write_requests(std::string(out)) == 1U;
    })) << sim_out();
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d2.level"),
                                             SCADA_OP_DIRECT, QUEUED)),
              SCADA_OK);
    EXPECT_TRUE(no_response(requester().result(0)));
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(requester().result(0), answered));
    EXPECT_TRUE(reads("d2.level", static_cast<std::int64_t>(QUEUED)));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 2U) << sim_out();
    EXPECT_EQ(write_connection(sim_out(), 2), 2) << sim_out();
    EXPECT_EQ(sim("writes gw 2 holding 2"), "writes 1");
}

// Test 41's other end (7.3, 8.8): d1's write times out with d2's order
// queued behind it, and the simulator refuses every new connection. d2's
// order is answered REJECTED COMM_FAIL by its expiry (2 s) with nothing
// sent; only d1's write reached the simulator.
TEST_F(ModbusWrites, AnOrderQueuedWhileNoReconnectComesIsCommFail) {
    constexpr std::int32_t COMM_FAIL = 25;
    constexpr std::chrono::seconds QUEUED_LIFETIME{2};
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    ASSERT_EQ(sim("listener gw refuse"), "ok");
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.level"),
                                             SCADA_OP_DIRECT, WRITTEN)),
              SCADA_OK);
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return write_requests(std::string(out)) == 1U;
    })) << sim_out();
    ASSERT_EQ(requester().post(0,
                               request_of(requester().handle("d2.level"),
                                          SCADA_OP_DIRECT, QUEUED),
                               QUEUED_LIFETIME),
              SCADA_OK);
    EXPECT_TRUE(no_response(requester().result(0)));
    EXPECT_TRUE(ended(requester().result(0), SCADA_RESULT_REJECTED, COMM_FAIL));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    EXPECT_EQ(sim("writes gw 2 holding 2"), "writes 0");
}

// Test 46 (8.8, R-19; annex A): a gateway's exception 0B (target silent)
// to d1's write is TIMEOUT NO_RESPONSE, sent once, the connection kept;
// its 0A (no path) is REJECTED COMM_FAIL, sent once.
TEST_F(ModbusWrites, AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection) {
    constexpr std::int32_t COMM_FAIL = 25;
    ASSERT_TRUE(start_writing({}));
    ASSERT_EQ(sim("fault gw 1 exception 11 function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    ASSERT_EQ(sim("clear gw 1"), "ok");
    ASSERT_EQ(sim("fault gw 1 exception 10 function 6"), "ok");
    EXPECT_TRUE(
        ended(direct("d1.level", WRITTEN), SCADA_RESULT_REJECTED, COMM_FAIL));
    // The connection kept: no close and no second connection before the
    // stop.
    const std::string before_the_stop = sim_out();
    EXPECT_EQ(closes_for(before_the_stop, "error") +
                  closes_for(before_the_stop, "peer"),
              0U)
        << before_the_stop;
    EXPECT_FALSE(read_again_on_a_second_connection(before_the_stop, 1));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 2U) << sim_out();
}

}  // namespace
}  // namespace scada::test::driver_it
