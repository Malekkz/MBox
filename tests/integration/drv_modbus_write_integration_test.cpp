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

#include <unistd.h>

#include <algorithm>
#include <array>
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

#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGKILL is POSIX's, declared here, not in <csignal>

namespace scada::test::driver_it {
namespace {

// The connections the simulator accepted in `out`: the driver's connects as
// the simulator saw them, which a test can wait on at once where the
// driver's `connects` is written every 10 s (D-389).
std::size_t accepts_in(std::string_view out) {
    std::size_t count = 0;
    for (std::size_t at = out.find("accepted "); at != std::string_view::npos;
         at = out.find("accepted ", at + 1)) {
        if (at == 0 || out[at - 1] == '\n') {
            ++count;
        }
    }
    return count;
}

// The Modbus functions read holding registers, write single coil, write
// single register, write multiple coils and write multiple registers.
constexpr int READ_HOLDING = 3;
constexpr int WRITE_COIL = 5;
constexpr int WRITE_REGISTER = 6;
constexpr int WRITE_COILS = 15;
constexpr int WRITE_REGISTERS = 16;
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

// What a test adds to the tree of two_outputs(): to each device, to d1's
// point level, and to out1.
struct Keys {
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::string_view device{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view level{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view out1{};
    // To d1 alone, and lines added to the simulator's map.
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view d1{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view map{};
    // Point lines added to d1, output lines added after out2, and their
    // tags.
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view points{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::string_view outputs{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::vector<std::string> tags{};
    // NOLINTNEXTLINE(readability-redundant-member-init): as above
    std::vector<std::string> bool_tags{};
};

// Channel c1 of `type` at `port`, reconnecting within 100 to 400 ms: devices d1
// (unit 1) and d2 (unit 2), each with p (holding 1) and level (holding 2,
// written), d2 with an identity check of holding 100, and the direct
// setpoints out1 on d1.level and out2 on d2.level; `keys` added.
std::string two_outputs(std::uint16_t port, const Keys& keys,
                        std::string_view type) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: " +
        std::string(type) + ", host: 127.0.0.1, port: " + std::to_string(port) +
        ", reconnect: { min: 100ms, max: 400ms } }\n"
        "    devices:\n";
    for (const std::string unit : {"1", "2"}) {
        text += "      - name: d";
        text += unit;
        text += "\n        unit_id: ";
        text += unit;
        text += "\n";
        text += keys.device;
        if (unit == "1") {
            text += keys.d1;
        }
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
            "          - { name: level, access: rw, storage: volatile";
        if (unit == "1") {
            text += keys.level;
        }
        text += ", address: { table: holding, register: 2, type: uint16 } }\n";
        if (unit == "1") {
            text += keys.points;
        }
    }
    text +=
        "outputs:\n"
        "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d1.level, no_feedback: true" +
        std::string(keys.out1) +
        " }\n"
        "  - { name: out2, area: a, safe_state: { value: 0 }, kind: "
        "setpoint, target: d2.level, no_feedback: true }\n";
    text += keys.outputs;
    return text;
}

// The channel's tags: each device's p and level, and `keys`' own.
std::vector<std::string> tags_of(const Keys& keys) {
    std::vector<std::string> tags{"d1.p", "d1.level", "d2.p", "d2.level"};
    tags.insert(tags.end(), keys.tags.begin(), keys.tags.end());
    return tags;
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
            request_unit == unit && function == READ_HOLDING && address == 1) {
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

// `result` is `status` with `reason` and the device's exception code `raw`
// in the lower half (DI 8.8, R-4).
::testing::AssertionResult ended_with_code(
    const std::optional<scada_write_result>& result, std::uint8_t status,
    std::int32_t reason, std::int32_t raw) {
    constexpr int REASON_SHIFT = 16;
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != status ||
        result->protocol_error != ((reason << REASON_SHIFT) | raw)) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

class ModbusWrites : public ModbusProcess {
protected:
    // The bodies of the tests that also run in RTU framing (#106, r-4);
    // the `tcp` tests of the same names call them.
    void a_connection_lost_during_a_write_is_no_response_and_not_resent();
    void write_timed_out_reset_not_resent();
    void order_queued_across_a_reconnect();
    void order_queued_with_no_reconnect();
    void gateways_answer_to_a_write();

    // The tree two_outputs() with `device_keys`, and `more`'s keys of
    // d1.level and out1, active against the
    // simulator (unit 2's register 1 UNIT_2_VALUE), out1 to out4 MANUAL,
    // the driver started, and d1.p and d2.p read GOOD. False (with a
    // failure) when any of it did not happen.
    bool start_writing(std::string_view device_keys, const Keys& more = {}) {
        with_requester({.sources = {"cmd"},
                        .tags = {{"out1.mode", "int64"},
                                 {"out2.mode", "int64"},
                                 {"out3.mode", "int64"},
                                 {"out4.mode", "int64"}}});
        // A device with `identify` has its identity tags (11.1): d2
        // always, d1 when its keys say so.
        std::vector<std::string> identified{"d2"};
        if (more.d1.find("identify") != std::string_view::npos) {
            identified.emplace_back("d1");
        }
        channels_ = {{.name = "c1",
                      .tags = tags_of(more),
                      .identified = identified,
                      .bool_tags = more.bool_tags}};
        start_tagd(channels_);
        const std::vector<std::uint16_t> ports = start_listeners(
            {"gw"},
            "device gw 2\nset gw 2 holding 1 " + std::to_string(UNIT_2_VALUE) +
                " 0\nset gw 2 holding " + std::to_string(IDENTITY_REGISTER) +
                " " + std::to_string(IDENTITY) + "\n" + std::string(more.map));
        if (ports.empty()) {
            ADD_FAILURE() << "no simulator";
            return false;
        }
        Keys keys = more;
        keys.device = device_keys;
        tree_ = two_outputs(ports.front(), keys, channel_type());
        activate(tree_, {"cmd"});
        requester_ = attached_requester();
        if (requester_ == nullptr) {
            return false;
        }
        if (!driver_started()) {
            return false;
        }
        observe();
        if (!reads("d1.p", SIM_VALUE) || !reads("d2.p", UNIT_2_VALUE)) {
            ADD_FAILURE() << "no reads: "
                          << (driver_.has_value() ? driver_->err() : "");
            return false;
        }
        return true;
    }

    // A requester of source `cmd` attached to the current generation, out1
    // to out4 MANUAL; null, with a failure, if it cannot be had.
    std::unique_ptr<Requester> attached_requester() {
        std::unique_ptr<Requester> attached =
            Requester::attach(base().string(), {"cmd"}, "modbus");
        if (attached == nullptr || !attached->write_int("out1.mode", MANUAL) ||
            !attached->write_int("out2.mode", MANUAL) ||
            !attached->write_int("out3.mode", MANUAL) ||
            !attached->write_int("out4.mode", MANUAL)) {
            ADD_FAILURE() << "no requester";
            return nullptr;
        }
        return attached;
    }

    // Generation 2 (DI 9.2, TD 11): one tag more, so another `config_hash`,
    // the same tree made active as version 2, then scada-tagd started again
    // on it, as an apply does. The requester of start_writing() stays
    // attached to the old generation.
    void change_generation() {
        add_process_tag("drv-modbus.more");
        prepare_tag_set(channels_);
        activate(tree_, {"cmd"}, 2, CONFIG_ID_2);
        restart_tagd();
    }

    // The driver started, kept in driver_. False (with a failure) if not.
    bool driver_started() {
        std::optional<ChildProcess> started =
            start_driver({"--store", store().string()});
        if (!started.has_value()) {
            ADD_FAILURE() << "no driver";
            return false;
        }
        driver_.emplace(std::move(*started));
        return true;
    }

    // The driver killed with SIGKILL, and its end seen.
    bool killed() {
        if (!driver_.has_value()) {
            return false;
        }
        static_cast<void>(driver_->send_signal(SIGKILL));
        const bool ended = driver_->wait_for_ending(WAIT_LIMIT).has_value();
        driver_.reset();
        return ended;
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

    // The integer tag `name` holds `value`, written after `since_ns`
    // (CLOCK_MONOTONIC): a value a restarted driver wrote, not one its
    // killed predecessor left (#606).
    bool holds_int_since(const std::string& name, std::int64_t value,
                         std::int64_t since_ns) {
        return eventually(
            handle(name), [value, since_ns](const scada_value& read) {
                return std::bit_cast<std::int64_t>(read.value) == value &&
                       read.update_mono_ns > since_ns;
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

    // The driver logged `record`.
    ::testing::AssertionResult driver_logs(std::string_view record) {
        if (!driver_.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        return logs(*driver_, record);
    }

    // The driver stops cleanly; nothing can be sent after.
    ::testing::AssertionResult stops() {
        if (!driver_.has_value()) {
            return ::testing::AssertionFailure() << "no driver";
        }
        return stops_cleanly(*driver_);
    }

    // What the driver wrote to standard error so far: its log.
    [[nodiscard]] std::string driver_err() const {
        return driver_.has_value() ? driver_->err() : std::string();
    }

    // The requester start_writing() attached.
    Requester& requester() { return *requester_; }

private:
    std::vector<ChannelTags> channels_;
    std::string tree_;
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
// error or time-out, and is not identity-checked again. Over
// `rtu_over_tcp` too (r-4): units behind one gateway.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusWrites::write_timed_out_reset_not_resent() {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    drain();
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    // A write that may still arrive closes the stream (7.3), with its own
    // reason: not "partial frame", which is a write cut off mid-frame (#403).
    EXPECT_TRUE(closed_for("write time-out"));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        // Unit 2's re-read can come a poll after unit 1's (#421).
        return closes_for(std::string(out), "error") == 1U &&
               read_again_on_a_second_connection(out, 1) &&
               read_again_on_a_second_connection(out, 2);
    })) << sim_out();
    EXPECT_TRUE(holds_int("sys.dev.d2.state", RUNNING));
    EXPECT_TRUE(reads("d2.p", UNIT_2_VALUE));
    // Every change stored since the fault: d2.p never left GOOD and d2's
    // state never left RUNNING, not only their last values.
    const std::vector<scada_change> changes = changes_since_drain();
    EXPECT_FALSE(left(changes, "d2.p"));
    EXPECT_FALSE(left(changes, "sys.dev.d2.state", RUNNING));
    // d2 kept its identity: no identity read of it on the new connection.
    EXPECT_FALSE(identity_read_again(sim_out())) << sim_out();
    EXPECT_TRUE(stops());
    // d2's counters as the stop wrote them (D-389).
    EXPECT_TRUE(holds_int("sys.dev.d2.errors", 0));
    EXPECT_TRUE(holds_int("sys.dev.d2.timeouts", 0));
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

TEST_F(ModbusWrites, AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent) {
    write_timed_out_reset_not_resent();
}

// Test 25 (7.3, 8.8): the simulator closes the connection when d1's write
// arrives. The DIRECT is TIMEOUT NO_RESPONSE, the driver reconnects and
// reads d1 again, and nothing is sent again after the reconnect.
void ModbusWrites::
    a_connection_lost_during_a_write_is_no_response_and_not_resent() {
    ASSERT_TRUE(start_writing({}));
    ASSERT_EQ(sim("fault gw 1 close function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return read_again_on_a_second_connection(out, 1);
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

TEST_F(ModbusWrites, AConnectionLostDuringAWriteIsNoResponseAndNotResent) {
    a_connection_lost_during_a_write_is_no_response_and_not_resent();
}

// Test 41 (7.3): d1's write times out while d2's order waits behind it in
// the worker's inbox (the worker's blocking wait carries the timed-out
// write through its close before it takes another order). After the reset and
// the reconnect, d2's order is written exactly once and answered OK; d1's is
// not sent again.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusWrites::order_queued_across_a_reconnect() {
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

TEST_F(ModbusWrites, AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt) {
    order_queued_across_a_reconnect();
}

// Test 41's other end (7.3, 8.8): d1's write times out with d2's order
// queued behind it, and the simulator refuses every new connection. d2's
// order is answered REJECTED COMM_FAIL by its expiry (2 s) with nothing
// sent; only d1's write reached the simulator.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusWrites::order_queued_with_no_reconnect() {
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

TEST_F(ModbusWrites, AnOrderQueuedWhileNoReconnectComesIsCommFail) {
    order_queued_with_no_reconnect();
}

// Test 46 (8.8, R-19; annex A): a gateway's exception 0B (target silent)
// to d1's write is TIMEOUT NO_RESPONSE, sent once, the connection kept;
// its 0A (no path) is REJECTED COMM_FAIL, sent once.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusWrites::gateways_answer_to_a_write() {
    constexpr std::int32_t COMM_FAIL = 25;
    constexpr std::int32_t UNREACHABLE = 0x0A;
    constexpr std::int32_t TARGET_SILENT = 0x0B;
    ASSERT_TRUE(start_writing({}));
    ASSERT_EQ(sim("fault gw 1 exception 11 function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN), TARGET_SILENT));
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    ASSERT_EQ(sim("clear gw 1"), "ok");
    ASSERT_EQ(sim("fault gw 1 exception 10 function 6"), "ok");
    EXPECT_TRUE(ended_with_code(direct("d1.level", WRITTEN),
                                SCADA_RESULT_REJECTED, COMM_FAIL, UNREACHABLE));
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

TEST_F(ModbusWrites, AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection) {
    gateways_answer_to_a_write();
}

// An exception the simulator answers to d1's write, and its outcome: the
// result's reason, with the code in the lower half (DI 8.8, R-4), and the
// write sent once (the `sent`th write in all).
struct WriteException {
    int code = 0;
    std::int32_t reason = 0;
    std::uint8_t status = SCADA_RESULT_REJECTED;
};

// The result of the DIRECT `each` was answered to, against `each`.
::testing::AssertionResult answered_as(
    const std::optional<scada_write_result>& result,
    const WriteException& each) {
    constexpr std::int32_t CODE_MASK = 0xFFFF;
    if (const ::testing::AssertionResult reason =
            ended(result, each.status, each.reason);
        !reason) {
        return reason;
    }
    const std::int32_t raw =
        result.has_value() ? result->protocol_error & CODE_MASK : -1;
    if (raw != each.code) {
        return ::testing::AssertionFailure() << "raw " << raw;
    }
    return ::testing::AssertionSuccess();
}

// The command path with Modbus outputs (driver interface 15: 21, 22, 23
// and 27; #105, slice f-3b): what the driver refuses never reaches the
// simulator.
class ModbusCommands : public ModbusWrites {
protected:
    // The bodies of the tests that also run in RTU framing (#106, r-4);
    // the `tcp` tests of the same names call them.
    void each_exception_to_a_write_is_its_outcome_and_sent_once();

    // Sets out1's mode tag to `mode` (1 AUTO, 2 MANUAL, 3 REMOTE).
    bool mode(std::int64_t value) {
        return requester().write_int("out1.mode", value);
    }

    // The result of `operation` of `value` on `target` from `source`.
    std::optional<scada_write_result> post(
        const std::string& target, std::uint8_t operation, std::uint64_t value,
        std::uint8_t source = SCADA_SOURCE_OPERATOR,
        std::uint64_t selection = 0) {
        return post_as(target, operation, value,
                       {.source = source,
                        .user = source == SCADA_SOURCE_OPERATOR ? 1U : 0U,
                        .selection = selection,
                        .type = SCADA_TYPE_INT64});
    }

    // Who posts a request, the selection it names, and its value's type.
    struct From {
        std::uint8_t source = SCADA_SOURCE_OPERATOR;
        std::uint32_t user = 1;
        std::uint64_t selection = 0;
        std::uint8_t type = SCADA_TYPE_INT64;
    };

    // The result of `operation` of `value` on `target` posted as `from`.
    std::optional<scada_write_result> post_as(const std::string& target,
                                              std::uint8_t operation,
                                              std::uint64_t value,
                                              const From& from) {
        scada_write_request request =
            request_of(requester().handle(target), operation, value);
        request.source = from.source;
        request.user_id = from.user;
        request.select_request_id = from.selection;
        request.value_type = from.type;
        return post_and_answer(requester(), request);
    }

    // d1's write answered with `each` by the simulator: its outcome, and
    // `sent` writes on the wire in all.
    ::testing::AssertionResult refused_once(const WriteException& each,
                                            std::size_t sent) {
        if (sim("fault gw 1 exception " + std::to_string(each.code) +
                " function 6") != "ok") {
            return ::testing::AssertionFailure() << "no fault";
        }
        ::testing::AssertionResult answered =
            answered_as(post("d1.level", SCADA_OP_DIRECT, WRITTEN), each);
        if (write_requests(sim_out()) != sent) {
            answered = ::testing::AssertionFailure()
                       << write_requests(sim_out()) << " writes\n"
                       << sim_out();
        }
        if (sim("clear gw 1") != "ok") {
            return ::testing::AssertionFailure() << "not cleared";
        }
        return answered << " (exception " << each.code << ")";
    }

    // The driver logged `record`.
    ::testing::AssertionResult logged(std::string_view record) {
        return driver_logs(record);
    }

    // The bodies of EachWriteFunctionIsWrittenOnTheWire and
    // ACoilOfADeviceWithoutFunction5IsWrittenWithFunction15, in the
    // channel_type()'s framing (#106, r-3b: the round trip of each write
    // function), defined below with the helpers they use.
    void writes_each_function();
    void writes_coil_5_on_then_off(std::uint64_t& answered);
    void writes_the_wide_setpoint(std::uint64_t& answered);
    void writes_a_coil_with_function_15();
};

// The simulator's read requests (function 3) of unit 1 that cover holding
// register 2, before its first write request (or in all of `out`).
std::size_t reads_of_register_2_before_the_write(const std::string& out) {
    std::size_t reads = 0;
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
        int quantity = 0;
        if (!(words >> kind >> time >> name >> client >> unit >> function >>
              address >> quantity) ||
            kind != "request" || unit != 1) {
            continue;
        }
        if (function == WRITE_REGISTER) {
            break;
        }
        if (function == READ_HOLDING && address <= 2 &&
            2 < address + quantity) {
            ++reads;
        }
    }
    return reads;
}

// Reasons of DI 9.4.
constexpr std::int32_t UNKNOWN_TARGET = 10;
constexpr std::int32_t WRONG_CONTROL_MODEL = 11;
constexpr std::int32_t INVALID_VALUE = 12;
constexpr std::int32_t NOT_SELECTED = 13;
constexpr std::int32_t ALREADY_SELECTED = 14;
constexpr std::int32_t SELECTION_MISMATCH = 15;
constexpr std::int32_t RATE_LIMITED = 18;
constexpr std::int32_t EXPIRED_BEFORE_SEND = 50;
// The mode tag's coding (DI 8.2, check 5).
constexpr std::int64_t AUTO = 1;
constexpr std::int64_t REMOTE = 3;
// A value outside uint16, the raw type of d1.level.
constexpr std::uint64_t PAST_UINT16 = 70'000;

// Test 21 (8.2): a request that fails a check of the driver is answered
// with its status and reason, and the simulator sees no write: check 2 (a
// point with no output), 3 (a SELECT on a direct output), 4 (a value past
// the raw type) and 5 (OPERATOR in AUTO; AUTO in MANUAL).
TEST_F(ModbusCommands, EachCheckRefusesWithItsReasonAndTheDeviceSeesNothing) {
    ASSERT_TRUE(start_writing({}));
    EXPECT_TRUE(ended(post("d1.p", SCADA_OP_DIRECT, WRITTEN),
                      SCADA_RESULT_REJECTED, UNKNOWN_TARGET));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_SELECT, WRITTEN),
                      SCADA_RESULT_REJECTED, WRONG_CONTROL_MODEL));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, PAST_UINT16),
                      SCADA_RESULT_REJECTED, INVALID_VALUE));
    ASSERT_TRUE(mode(AUTO));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN),
                      SCADA_RESULT_NOT_AUTHORISED, 0));
    ASSERT_TRUE(mode(MANUAL));
    EXPECT_TRUE(
        ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN, SCADA_SOURCE_AUTO),
              SCADA_RESULT_NOT_AUTHORISED, 0));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// Test 22 (8.6) on an sbo Modbus output: a second SELECT is
// ALREADY_SELECTED; a change of the mode tag ends the selection, whose
// OPERATE is then NOT_SELECTED; a new SELECT and its OPERATE write once;
// an OPERATE of another value than its SELECT's is SELECTION_MISMATCH.
// Only the one OPERATE reached the simulator.
TEST_F(ModbusCommands, SelectionsFollowTheirRulesAndOnlyAnOperateWrites) {
    ASSERT_TRUE(start_writing({}, {.out1 = ", sbo: true"}));
    std::uint64_t first = 0;
    ASSERT_TRUE(answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), first));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_SELECT, WRITTEN),
                      SCADA_RESULT_REJECTED, ALREADY_SELECTED));
    ASSERT_TRUE(mode(REMOTE));
    ASSERT_TRUE(mode(MANUAL));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_OPERATE, WRITTEN,
                           SCADA_SOURCE_OPERATOR, first),
                      SCADA_RESULT_REJECTED, NOT_SELECTED));
    std::uint64_t second = 0;
    ASSERT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), second));
    std::uint64_t operated = 0;
    EXPECT_TRUE(answered_ok(post("d1.level", SCADA_OP_OPERATE, WRITTEN,
                                 SCADA_SOURCE_OPERATOR, second),
                            operated));
    std::uint64_t third = 0;
    ASSERT_TRUE(answered_ok(post("d1.level", SCADA_OP_SELECT, QUEUED), third));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_OPERATE, WRITTEN,
                           SCADA_SOURCE_OPERATOR, third),
                      SCADA_RESULT_REJECTED, SELECTION_MISMATCH));
    EXPECT_TRUE(reads("d1.level", static_cast<std::int64_t>(WRITTEN)));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 23 (8.7, check 11): d1's write is answered 1.5 s late; d2's order,
// posted behind it with a lifetime of 500 ms, expires in the worker's
// queue: EXPIRED EXPIRED_BEFORE_SEND, and never sent.
TEST_F(ModbusCommands, AnOrderExpiringInTheQueueIsExpiredAndNotSent) {
    constexpr std::chrono::milliseconds SHORT_LIFETIME{500};
    ASSERT_TRUE(start_writing("        write_timeout: 3s\n"));
    ASSERT_EQ(sim("fault gw 1 delay 1500 function 6"), "ok");
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.level"),
                                             SCADA_OP_DIRECT, WRITTEN)),
              SCADA_OK);
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return write_requests(std::string(out)) == 1U;
    })) << sim_out();
    ASSERT_EQ(requester().post(0,
                               request_of(requester().handle("d2.level"),
                                          SCADA_OP_DIRECT, QUEUED),
                               SHORT_LIFETIME),
              SCADA_OK);
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(requester().result(0), answered));
    EXPECT_TRUE(ended(requester().result(0), SCADA_RESULT_EXPIRED,
                      EXPIRED_BEFORE_SEND));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    EXPECT_EQ(sim("writes gw 2 holding 2"), "writes 0");
}

// Test 27 (8.9): d1.level takes a write at most every 10 s. Its first
// write is never answered, but its first byte was sent, so it counts: the
// next DIRECT from OPERATOR, from REMOTE and from AUTO, each in its mode,
// is REJECTED RATE_LIMITED, and only the first write reached the
// simulator.
TEST_F(ModbusCommands, ARateLimitCountsAtTheFirstByteAndRefusesEverySource) {
    ASSERT_TRUE(start_writing(
        WRITE_TIMES_OUT, {.level = ", write_limits: { min_interval: 10s }"}));
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    EXPECT_TRUE(no_response(post("d1.level", SCADA_OP_DIRECT, WRITTEN)));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, QUEUED),
                      SCADA_RESULT_REJECTED, RATE_LIMITED));
    ASSERT_TRUE(mode(REMOTE));
    EXPECT_TRUE(
        ended(post("d1.level", SCADA_OP_DIRECT, QUEUED, SCADA_SOURCE_REMOTE),
              SCADA_RESULT_REJECTED, RATE_LIMITED));
    ASSERT_TRUE(mode(AUTO));
    EXPECT_TRUE(
        ended(post("d1.level", SCADA_OP_DIRECT, QUEUED, SCADA_SOURCE_AUTO),
              SCADA_RESULT_REJECTED, RATE_LIMITED));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 26 (8.3, 8.4): d1.level, a whole register, is polled every 10 s
// (`slow`). After its first poll, a DIRECT writes it: the simulator sees
// no read of the register between that poll and the write, and one write
// (function 6).
TEST_F(ModbusCommands, AWholeWordCommandReadsNothingBeforeItsOneWrite) {
    ASSERT_TRUE(start_writing({}, {.level = ", poll_group: slow"}));
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return reads_of_register_2_before_the_write(std::string(out)) == 1U;
    })) << sim_out();
    std::uint64_t answered = 0;
    EXPECT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_DIRECT, WRITTEN), answered));
    EXPECT_TRUE(stops());
    EXPECT_EQ(reads_of_register_2_before_the_write(sim_out()), 1U) << sim_out();
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 28 (TD conformance test 17, with a driver): d1's write is answered
// 2 s late, and the driver is killed (SIGKILL) once the simulator has it.
// Started again, the driver reads d1 again and executes a new DIRECT; the
// request the dead driver took is never executed again: two writes in
// all, the second of the new value. The claim behind it is the tag
// library's and the framework's, whose tests break it
// (`KilledWithRequests.*`). The DIRECT is posted once the restarted
// driver has d1 RUNNING again (#606): posted while d1 is still
// connecting, it is rightly REJECTED DEVICE_UNAVAILABLE (check 8).
TEST_F(ModbusCommands, ARequestTakenByAKilledDriverIsNeverExecutedTwice) {
    ASSERT_TRUE(start_writing("        write_timeout: 5s\n"));
    ASSERT_EQ(sim("fault gw 1 delay 2000 function 6"), "ok");
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.level"),
                                             SCADA_OP_DIRECT, WRITTEN)),
              SCADA_OK);
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return write_requests(std::string(out)) == 1U;
    })) << sim_out();
    ASSERT_TRUE(killed());
    ASSERT_EQ(sim("clear gw 1"), "ok");
    // steady_clock is CLOCK_MONOTONIC on Linux, the clock of update_mono_ns.
    const std::int64_t restarted_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    ASSERT_TRUE(driver_started());
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return read_again_on_a_second_connection(out, 1);
    })) << sim_out();
    ASSERT_TRUE(holds_int_since("sys.dev.d1.state", RUNNING, restarted_ns));
    std::uint64_t answered = 0;
    EXPECT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_DIRECT, QUEUED), answered));
    EXPECT_TRUE(reads("d1.level", static_cast<std::int64_t>(QUEUED)));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 2U) << sim_out();
}

// Whether the simulator read a request stamped at or after `at_ns`
// (CLOCK_MONOTONIC): time has passed by its clock, not by a sleep.
bool a_request_at_or_after(std::string_view out, std::int64_t at_ns) {
    std::istringstream lines{std::string(out)};
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::int64_t time = 0;
        if (words >> kind >> time && kind == "request" && time >= at_ns) {
            return true;
        }
    }
    return false;
}

// The CLOCK_MONOTONIC time (ns) of the simulator's answer to the last read
// of unit 1's identity register (holding 100) in `out`, 0 when not yet
// answered: the next `answer` line of its connection, which has one
// request in flight at a time.
std::int64_t identity_answered_ns(const std::string& out) {
    std::istringstream lines(out);
    std::string line;
    std::string waiting;  // the connection of the read not yet answered
    std::int64_t answered = 0;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::int64_t time = 0;
        std::string name;
        std::string client;
        int unit = 0;
        int function = 0;
        int address = 0;
        if (!(words >> kind >> time >> name >> client)) {
            continue;
        }
        if (kind == "request" && words >> unit >> function >> address &&
            unit == 1 && function == READ_HOLDING &&
            address == IDENTITY_REGISTER) {
            waiting = client;
            answered = 0;
        } else if (kind == "answer" && !waiting.empty() && client == waiting) {
            answered = time;
            waiting.clear();
        }
    }
    return answered;
}

// The CLOCK_MONOTONIC time now (ns), the simulator's clock.
std::int64_t monotonic_now_ns() {
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec * NS_PER_S) + now.tv_nsec;
}

// Test 43 (8.2 check 8, R-12): d1 has an identity check (holding 100
// equals 9). Its reads are made silent until it is DEMOTED, and a DIRECT
// then is REJECTED DEVICE_UNAVAILABLE. Once its reads are answered again a
// probe recovers it to INITIALISING, and its identity read is answered 4 s
// late, within its 5 s time-out: a DIRECT meanwhile is REJECTED
// DEVICE_UNAVAILABLE as well. Nothing is written; d1 is then RUNNING. That
// the second DIRECT came while the identity read was pending is proved by
// order, not by time (the systems review of PR 404): the post is stamped
// before the simulator's answer to the read.
TEST_F(ModbusCommands, ACommandBeforeTheIdentityCheckIsUnavailable) {
    constexpr std::int32_t DEVICE_UNAVAILABLE = 27;
    constexpr std::int64_t DEMOTED = 4;
    constexpr std::int64_t INITIALISING = 2;
    ASSERT_TRUE(start_writing(
        {}, {.d1 = "        timeout: 5s\n"
                   "        retries: 0\n"
                   "        demote_after: 1\n"
                   "        backoff: 1s\n"
                   "        identify: [ { address: { table: holding, "
                   "register: 100, type: uint16 }, equals: 9 } ]\n",
             .map = "set gw 1 holding 100 9\n"}));
    ASSERT_EQ(sim("fault gw 1 silent function 3"), "ok");
    ASSERT_TRUE(holds_int("sys.dev.d1.state", DEMOTED));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN),
                      SCADA_RESULT_REJECTED, DEVICE_UNAVAILABLE));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    ASSERT_EQ(sim("fault gw 1 delay 4000 function 3 addresses 100 100"), "ok");
    ASSERT_TRUE(holds_int("sys.dev.d1.state", INITIALISING));
    const std::int64_t posted_ns = monotonic_now_ns();
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN),
                      SCADA_RESULT_REJECTED, DEVICE_UNAVAILABLE));
    EXPECT_TRUE(holds_int("sys.dev.d1.state", RUNNING));
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return identity_answered_ns(std::string(out)) != 0;
    })) << sim_out();
    EXPECT_LT(posted_ns, identity_answered_ns(sim_out()))
        << "the DIRECT was posted after the identity read was answered\n"
        << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// Test 22, rules 4 and 6 and the end of a selection (8.6), on out1 with
// `sbo` and a 1 s `select_timeout`: in REMOTE, a SELECT from REMOTE holds
// it and a DIRECT from REMOTE is REJECTED SELECTED; in MANUAL, a DIRECT
// from OPERATOR is WRONG_CONTROL_MODEL (check 3), an OPERATE
// by another user than the SELECT's is SELECTION_MISMATCH; a CANCEL of
// the selection is OK, and a second CANCEL OK NOTHING_TO_CANCEL; a
// selection left alone ends at its time-out (logged), and its OPERATE is
// then NOT_SELECTED. Nothing reaches the simulator.
TEST_F(ModbusCommands, ASelectionRefusesADirectAndEndsByCancelOrTimeout) {
    constexpr std::int32_t NOTHING_TO_CANCEL = 2;
    constexpr std::int32_t SELECTED = 28;
    constexpr std::uint32_t OTHER_USER = 2;
    constexpr std::int64_t PAST_THE_TIMEOUT_NS = 1'200'000'000;
    ASSERT_TRUE(start_writing({}, {.out1 = ", sbo: true, select_timeout: 1s"}));
    ASSERT_TRUE(mode(REMOTE));
    std::uint64_t remote = 0;
    ASSERT_TRUE(answered_ok(
        post("d1.level", SCADA_OP_SELECT, WRITTEN, SCADA_SOURCE_REMOTE),
        remote));
    EXPECT_TRUE(
        ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN, SCADA_SOURCE_REMOTE),
              SCADA_RESULT_REJECTED, SELECTED));
    ASSERT_TRUE(mode(MANUAL));
    // Check 3: a DIRECT from OPERATOR on an sbo output.
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_DIRECT, WRITTEN),
                      SCADA_RESULT_REJECTED, WRONG_CONTROL_MODEL));
    std::uint64_t first = 0;
    ASSERT_TRUE(answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), first));
    EXPECT_TRUE(ended(post_as("d1.level", SCADA_OP_OPERATE, WRITTEN,
                              {.user = OTHER_USER, .selection = first}),
                      SCADA_RESULT_REJECTED, SELECTION_MISMATCH));
    std::uint64_t cancelled = 0;
    EXPECT_TRUE(answered_ok(post("d1.level", SCADA_OP_CANCEL, WRITTEN,
                                 SCADA_SOURCE_OPERATOR, first),
                            cancelled));
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_CANCEL, WRITTEN,
                           SCADA_SOURCE_OPERATOR, first),
                      SCADA_RESULT_OK, NOTHING_TO_CANCEL));
    std::uint64_t second = 0;
    ASSERT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), second));
    const std::int64_t past_ns = monotonic_now_ns() + PAST_THE_TIMEOUT_NS;
    ASSERT_TRUE(sim_says([past_ns](std::string_view out) {
        return a_request_at_or_after(out, past_ns);
    })) << sim_out();
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_OPERATE, WRITTEN,
                           SCADA_SOURCE_OPERATOR, second),
                      SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(logged(R"(MESSAGE_ID="driver-selection-ended" OUTPUT="out1" )"
                       R"(REASON="timeout")"));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// Test 26 with the rule annex A and CS A.5 state for a mask command: reset,
// a single command on a bool point of holding 7 whose write is `{ mask:
// 0x0010 }`, writes the mask alone. The simulator holds 0xFF00 in the
// register; after the DIRECT, raw7 (the same register as a whole word)
// reads exactly 0x0010: the other bits were not kept, as a read-modify-
// write would keep them.
TEST_F(ModbusCommands, AMaskCommandWritesExactlyItsMask) {
    constexpr std::int64_t MASK = 0x0010;
    ASSERT_TRUE(start_writing(
        {},
        {.map = "set gw 1 holding 7 65280\n",
         .points = "          - { name: reset, access: rw, storage: volatile, "
                   "address: { table: holding, register: 7, type: bool, "
                   "write: { mask: 0x0010 } } }\n"
                   "          - { name: raw7, address: { table: holding, "
                   "register: 7, type: uint16 } }\n",
         .outputs = "  - { name: out3, area: a, safe_state: hold, kind: "
                    "single, target: d1.reset, no_feedback: true }\n",
         .tags = {"d1.raw7"},
         .bool_tags = {"d1.reset"}}));
    EXPECT_TRUE(reads("d1.raw7", 0xFF00));
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(
        post_as("d1.reset", SCADA_OP_DIRECT, 1, {.type = SCADA_TYPE_BOOL}),
        answered));
    EXPECT_TRUE(reads("d1.raw7", MASK));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// A request line of the simulator: its time, function, address and
// quantity (`request TIME NAME CLIENT UNIT FUNCTION ADDRESS QUANTITY TID`).
struct WriteSeen {
    std::int64_t time_ns = 0;
    int function = 0;
    int address = 0;
    int quantity = 0;
};

// The simulator's write requests (functions 5, 6, 15, 16) to unit 1.
std::vector<WriteSeen> writes_to_unit_1(const std::string& out) {
    std::vector<WriteSeen> seen;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string name;
        std::string client;
        int unit = 0;
        WriteSeen write;
        if (words >> kind >> write.time_ns >> name >> client >> unit >>
                write.function >> write.address >> write.quantity &&
            kind == "request" && unit == 1 &&
            std::ranges::find(WRITE_FUNCTIONS, write.function) !=
                WRITE_FUNCTIONS.end()) {
            seen.push_back(write);
        }
    }
    return seen;
}

// `seen` holds exactly one write, of `function` at `address` for
// `quantity` units.
::testing::AssertionResult one_write(const std::vector<WriteSeen>& seen,
                                     int function, int address, int quantity) {
    if (seen.size() != 1 || seen[0].function != function ||
        seen[0].address != address || seen[0].quantity != quantity) {
        ::testing::AssertionResult failure = ::testing::AssertionFailure();
        failure << seen.size() << " writes:";
        for (const WriteSeen& write : seen) {
            failure << " (function " << write.function << ", address "
                    << write.address << ", quantity " << write.quantity << ")";
        }
        return failure;
    }
    return ::testing::AssertionSuccess();
}

// d1's coil c (coil 5) and its single command out3, and its 32-bit
// setpoint w32 (holding 10 and 11) and out4.
constexpr std::string_view COIL_AND_WIDE_POINTS =
    "          - { name: c, access: rw, storage: volatile, address: { "
    "table: coil, register: 5 } }\n"
    "          - { name: w32, access: rw, storage: volatile, address: { "
    "table: holding, register: 10, type: int32 } }\n";
constexpr std::string_view COIL_AND_WIDE_OUTPUTS =
    "  - { name: out3, area: a, safe_state: hold, kind: single, target: "
    "d1.c, no_feedback: true }\n"
    "  - { name: out4, area: a, safe_state: hold, kind: setpoint, target: "
    "d1.w32, no_feedback: true }\n";
constexpr std::string_view COIL_AND_WIDE_MAP =
    "set gw 1 coil 5 0\nset gw 1 holding 10 0 0\n";

// Acceptance of #105, each write function against the simulator (annex A,
// CS A.5): a single command on coil 5 is function 5, and the coil reads
// on, then off after a second command (the simulator refuses any coil
// value but 0xFF00 and 0x0000 with 03); a 32-bit setpoint is function 16
// of two registers, and reads the value written. (Function 6 is every
// other write test's.)
void ModbusCommands::writes_each_function() {
    ASSERT_TRUE(start_writing({}, {.map = COIL_AND_WIDE_MAP,
                                   .points = COIL_AND_WIDE_POINTS,
                                   .outputs = COIL_AND_WIDE_OUTPUTS,
                                   .tags = {"d1.w32"},
                                   .bool_tags = {"d1.c"}}));
    std::uint64_t answered = 0;
    writes_coil_5_on_then_off(answered);
    if (HasFatalFailure()) {
        return;
    }
    writes_the_wide_setpoint(answered);
}

// Split from writes_each_function to keep each part readable: the coil
// part, function 5 on then off.
void ModbusCommands::writes_coil_5_on_then_off(std::uint64_t& answered) {
    ASSERT_TRUE(answered_ok(
        post_as("d1.c", SCADA_OP_DIRECT, 1, {.type = SCADA_TYPE_BOOL}),
        answered));
    EXPECT_TRUE(one_write(writes_to_unit_1(sim_out()), WRITE_COIL, 5, 1))
        << sim_out();
    EXPECT_TRUE(reads("d1.c", 1));
    ASSERT_TRUE(answered_ok(
        post_as("d1.c", SCADA_OP_DIRECT, 0, {.type = SCADA_TYPE_BOOL}),
        answered));
    EXPECT_TRUE(reads("d1.c", 0));
}

// The setpoint part, function 16 of two registers, then the three writes
// on the wire.
void ModbusCommands::writes_the_wide_setpoint(std::uint64_t& answered) {
    constexpr std::int64_t WIDE = 100'000;
    ASSERT_TRUE(answered_ok(post("d1.w32", SCADA_OP_DIRECT, WIDE), answered));
    EXPECT_TRUE(reads("d1.w32", WIDE));
    EXPECT_TRUE(stops());
    const std::vector<WriteSeen> seen = writes_to_unit_1(sim_out());
    ASSERT_EQ(seen.size(), 3U) << sim_out();
    EXPECT_TRUE(one_write({seen[1]}, WRITE_COIL, 5, 1)) << sim_out();
    EXPECT_TRUE(one_write({seen[2]}, WRITE_REGISTERS, 10, 2)) << sim_out();
}

TEST_F(ModbusCommands, EachWriteFunctionIsWrittenOnTheWire) {
    writes_each_function();
}

// Function 15 (annex A.1): d1 lists no function 5, so its single command
// on coil 5 is function 15 of one coil, and the coil reads on.
void ModbusCommands::writes_a_coil_with_function_15() {
    ASSERT_TRUE(
        start_writing({}, {.d1 = "        functions: [1, 3, 6, 15, 16]\n",
                           .map = COIL_AND_WIDE_MAP,
                           .points = COIL_AND_WIDE_POINTS,
                           .outputs = COIL_AND_WIDE_OUTPUTS,
                           .tags = {"d1.w32"},
                           .bool_tags = {"d1.c"}}));
    std::uint64_t answered = 0;
    ASSERT_TRUE(answered_ok(
        post_as("d1.c", SCADA_OP_DIRECT, 1, {.type = SCADA_TYPE_BOOL}),
        answered));
    EXPECT_TRUE(reads("d1.c", 1));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(one_write(writes_to_unit_1(sim_out()), WRITE_COILS, 5, 1))
        << sim_out();
}

TEST_F(ModbusCommands, ACoilOfADeviceWithoutFunction5IsWrittenWithFunction15) {
    writes_a_coil_with_function_15();
}

// Test 4 and acceptance of #105 for writes (annex A, DI 8.8): each
// exception the simulator answers to d1's write gives its outcome, with
// the code in the result's lower half, and the write was sent once: 01
// REJECTED NOT_SUPPORTED, 02 and 03 REJECTED INVALID_VALUE, 04 REJECTED
// REJECTED_MODE, 06 REJECTED BUSY, and 05, a code annex A does not name,
// DEVICE_ERROR DEVICE_FAULT. A gateway's 0A and 0B, whose outcomes
// differ, are AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection's.
void ModbusCommands::each_exception_to_a_write_is_its_outcome_and_sent_once() {
    constexpr std::int32_t NOT_SUPPORTED_REASON = 24;
    constexpr std::int32_t REJECTED_MODE = 23;
    constexpr std::int32_t BUSY = 19;
    constexpr std::int32_t DEVICE_FAULT = 31;
    constexpr std::array<WriteException, 6> CASES{
        {{.code = 1, .reason = NOT_SUPPORTED_REASON},
         {.code = 2, .reason = INVALID_VALUE},
         {.code = 3, .reason = INVALID_VALUE},
         {.code = 4, .reason = REJECTED_MODE},
         {.code = 5,
          .reason = DEVICE_FAULT,
          .status = SCADA_RESULT_DEVICE_ERROR},
         {.code = 6, .reason = BUSY}}};
    ASSERT_TRUE(start_writing({}));
    std::size_t sent = 0;
    for (const WriteException& each : CASES) {
        EXPECT_TRUE(refused_once(each, ++sent));
    }
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), sent) << sim_out();
}

TEST_F(ModbusCommands, EachExceptionToAWriteIsItsOutcomeAndSentOnce) {
    each_exception_to_a_write_is_its_outcome_and_sent_once();
}

// Test 12, writes (6.4): d1 takes a write at most every 500 ms. Two
// DIRECTs posted at once, to out1 (holding 2) and out4 (holding 10 and
// 11), are both written, at least 500 ms apart by the simulator's clock
// (less 10 ms for delivery, as the read spacing allows).
TEST_F(ModbusCommands, WritesToADeviceAreSpacedByItsWriteInterval) {
    constexpr std::int64_t INTERVAL_NS = 500'000'000;
    constexpr std::int64_t JITTER_NS = 10'000'000;
    ASSERT_TRUE(start_writing({}, {.d1 = "        min_write_interval: 500ms\n",
                                   .map = COIL_AND_WIDE_MAP,
                                   .points = COIL_AND_WIDE_POINTS,
                                   .outputs = COIL_AND_WIDE_OUTPUTS,
                                   .tags = {"d1.w32"},
                                   .bool_tags = {"d1.c"}}));
    ASSERT_EQ(
        requester().post_all(0, {request_of(requester().handle("d1.level"),
                                            SCADA_OP_DIRECT, WRITTEN),
                                 request_of(requester().handle("d1.w32"),
                                            SCADA_OP_DIRECT, QUEUED)}),
        SCADA_OK);
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(requester().result(0), answered));
    EXPECT_TRUE(answered_ok(requester().result(0), answered));
    EXPECT_TRUE(stops());
    const std::vector<WriteSeen> seen = writes_to_unit_1(sim_out());
    ASSERT_EQ(seen.size(), 2U) << sim_out();
    EXPECT_GE(seen[1].time_ns - seen[0].time_ns, INTERVAL_NS - JITTER_NS)
        << sim_out();
}

// The transaction id (annex A): the simulator answers d1's write with
// another transaction id. The answer is not taken for the write's: the
// DIRECT is TIMEOUT NO_RESPONSE, never OK, and the write was sent once.
// The dropped frame is logged (11.3; DI 0.26, D-288) without
// RECEIVED_UNIT: a TCP frame's unit does not tell whose it is.
TEST_F(ModbusCommands, AWriteAnswerWithAnotherTransactionIdIsNotTaken) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 other_tid function 6"), "ok");
    EXPECT_TRUE(no_response(post("d1.level", SCADA_OP_DIRECT, WRITTEN)));
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-stale-frame" CHANNEL="c1" )"
                            R"(DEVICE="d1" EXPECTED_UNIT="1" COUNT=")"));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// The simulator's reads of unit 1's identity register (holding 100).
std::size_t identity_reads(const std::string& out) {
    std::size_t count = 0;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        std::string client;
        int unit = 0;
        int function = 0;
        int address = 0;
        if (words >> kind >> time >> name >> client >> unit >> function >>
                address &&
            kind == "request" && unit == 1 && function == READ_HOLDING &&
            address == IDENTITY_REGISTER) {
            ++count;
        }
    }
    return count;
}

// d1's identity check (holding 100 equals 9), its time-out long enough for
// an identity read answered 4 s late, and its restart indication: its
// uptime `up` (holding 7) going back.
constexpr std::string_view RESTARTS =
    "        timeout: 5s\n"
    "        identify: [ { address: { table: holding, register: 100, type: "
    "uint16 }, equals: 9 } ]\n"
    "        restart_indication:\n"
    "          - { point: up, rule: decreases }\n";
constexpr std::string_view UPTIME =
    "          - { name: up, address: { table: holding, register: 7, type: "
    "uint16 } }\n";

// Test 20 (3.5, 8.6): d1 restarts, which its uptime going back from 100 to
// its first value, 5, after the simulator's `restart` shows, while out1
// (`sbo`) is selected. The restart is counted; d1 is INITIALISING while its
// new identity read is answered 4 s late, then RUNNING, with two identity
// reads in all, the start's and the restart's; the selection ended with the
// restart (logged), so its OPERATE is NOT_SELECTED and nothing is written.
TEST_F(ModbusCommands,
       ARestartIsInitialisingChecksTheIdentityAndEndsASelection) {
    constexpr std::int64_t INITIALISING = 2;
    constexpr std::int64_t UP_BEFORE = 100;
    ASSERT_TRUE(start_writing({}, {.out1 = ", sbo: true",
                                   .d1 = RESTARTS,
                                   .map = "set gw 1 holding 100 9\n"
                                          "set gw 1 holding 7 5\n",
                                   .points = UPTIME,
                                   .tags = {"d1.up"}}));
    ASSERT_TRUE(holds_int("sys.dev.d1.state", RUNNING));
    ASSERT_EQ(sim("set gw 1 holding 7 " + std::to_string(UP_BEFORE)), "ok");
    ASSERT_TRUE(reads("d1.up", UP_BEFORE));
    std::uint64_t selection = 0;
    ASSERT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), selection));
    ASSERT_EQ(sim("fault gw 1 delay 4000 function 3 addresses 100 100"), "ok");
    ASSERT_EQ(sim("restart gw 1 0"), "ok");
    EXPECT_TRUE(holds_int("sys.dev.d1.state", INITIALISING));
    EXPECT_TRUE(holds_int("sys.dev.d1.state", RUNNING));
    EXPECT_EQ(identity_reads(sim_out()), 2U) << sim_out();
    EXPECT_TRUE(ended(post("d1.level", SCADA_OP_OPERATE, WRITTEN,
                           SCADA_SOURCE_OPERATOR, selection),
                      SCADA_RESULT_REJECTED, NOT_SELECTED));
    EXPECT_TRUE(logged(R"(MESSAGE_ID="driver-selection-ended" OUTPUT="out1" )"
                       R"(REASON="device restart")"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.dev.d1.restarts", 1));  // as the stop wrote it
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// How long a requester waits to see that no result comes.
constexpr std::chrono::milliseconds NONE_WITHIN{500};
// ABORTED's reason NOT_STARTED in a result's upper half (DI 9.4).
constexpr std::int32_t NOT_STARTED = 60;

// Test 30, the requests (DI 9.2, 8.8): d1's write is answered 5 s late,
// and d2's order is taken behind it (the request after it, refused at once
// since d1.p is no output's target, says so), when the generation changes.
// The whole change (the new tag set, version 2 made active, scada-tagd
// restarted, the driver seeing the retire) must end inside that hold; 5 s
// leaves a loaded or sanitizer runner its margin (the C++ review of PR 411).
// d2's order is answered ABORTED NOT_STARTED as the old generation retires,
// and d1's write, still in flight then, is executed once and answered OK
// after it, before the detach. Nothing more is answered to the old
// requester, none to a requester of the new generation, and nothing more
// reaches the simulator: one write, of d1, none of d2. The new generation
// reads d1 again. A request still in the library's queue at the change,
// ABORTED by the library, needs the command thread held from taking it, which
// scada-drv-modbus has no switch for: the framework's
// `GenerationChange.EachRequestIsAnsweredOnceAndNoneIsActedOnAfterIt`.
TEST_F(ModbusCommands,
       AGenerationChangeAnswersEachTakenWriteOnceAndActsOnNone) {
    ASSERT_TRUE(start_writing("        write_timeout: 8s\n"));
    ASSERT_EQ(sim("fault gw 1 delay 5000 function 6"), "ok");
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.level"),
                                             SCADA_OP_DIRECT, WRITTEN)),
              SCADA_OK);
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return write_requests(std::string(out)) == 1U;
    })) << sim_out();
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d2.level"),
                                             SCADA_OP_DIRECT, QUEUED)),
              SCADA_OK);
    ASSERT_EQ(requester().post(0, request_of(requester().handle("d1.p"),
                                             SCADA_OP_DIRECT, 1)),
              SCADA_OK);
    ASSERT_TRUE(
        ended(requester().result(0), SCADA_RESULT_REJECTED, UNKNOWN_TARGET));
    change_generation();
    ASSERT_TRUE(logged(R"(MESSAGE_ID="driver-generation-retiring")"));
    EXPECT_TRUE(
        ended(requester().result(0), SCADA_RESULT_ABORTED, NOT_STARTED));
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(requester().result(0), answered));
    ASSERT_TRUE(logged(R"(MESSAGE_ID="driver-generation-changed")"));
    EXPECT_FALSE(requester().result(0, NONE_WITHIN).has_value());
    const std::unique_ptr<Requester> again = attached_requester();
    ASSERT_NE(again, nullptr);
    EXPECT_FALSE(again->result(0, NONE_WITHIN).has_value());
    observe();
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    EXPECT_EQ(sim("writes gw 1 holding 2"), "writes 1");
    EXPECT_EQ(sim("writes gw 2 holding 2"), "writes 0");
}

// The OPERATE by `again` naming `selection` is REJECTED NOT_SELECTED.
// Until the driver sees the new requester's out1.mode, at its library's
// next look (at most 1 s, TD 11.2), check 5 refuses it NOT_AUTHORISED with
// no reason, and it is asked again; any other answer ends it (#376).
::testing::AssertionResult not_selected_in(Requester& again,
                                           std::uint64_t selection) {
    scada_write_request named =
        request_of(again.handle("d1.level"), SCADA_OP_OPERATE, WRITTEN);
    named.select_request_id = selection;
    const auto until = std::chrono::steady_clock::now() + WAIT_LIMIT;
    while (std::chrono::steady_clock::now() < until) {
        const scada_write_result answer =
            post_and_answer(again, named).value_or(scada_write_result{});
        if (answer.status == SCADA_RESULT_NOT_AUTHORISED &&
            answer.protocol_error == 0) {
            continue;
        }
        return ended(answer, SCADA_RESULT_REJECTED, NOT_SELECTED);
    }
    return ::testing::AssertionFailure() << "check 5 refused it throughout";
}

// Test 30, the selection: out1 (`sbo`) is selected in the old generation;
// in the new one, where request ids start again, an OPERATE naming the old
// selection is NOT_SELECTED, and nothing is written.
TEST_F(ModbusCommands, ASelectionOfTheOldGenerationCannotBeOperated) {
    ASSERT_TRUE(start_writing({}, {.out1 = ", sbo: true"}));
    std::uint64_t selection = 0;
    ASSERT_TRUE(
        answered_ok(post("d1.level", SCADA_OP_SELECT, WRITTEN), selection));
    change_generation();
    ASSERT_TRUE(logged(R"(MESSAGE_ID="driver-generation-changed")"));
    const std::unique_ptr<Requester> again = attached_requester();
    ASSERT_NE(again, nullptr);
    observe();
    ASSERT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(not_selected_in(*again, selection));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 0U) << sim_out();
}

// --- rtu_over_tcp (#106, slice r-3b) ---------------------------------------

class ModbusRtuOverTcpWrites : public ModbusWrites {
protected:
    ModbusRtuOverTcpWrites() { use_rtu_over_tcp(); }
};

// DI 7.3 and 8.9 on `rtu_over_tcp`: the gateway never answers d1's write.
// The DIRECT is TIMEOUT NO_RESPONSE, the connection is closed abortively
// for the write time-out, as on `tcp`, d1 is read again on a new
// connection, and the write was sent once: a write is never retried.
TEST_F(ModbusRtuOverTcpWrites, AWriteTimeOutIsNoResponseClosesAndIsNotResent) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 silent function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(closed_for("write time-out"));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return accepts_in(out) >= 2;
    })) << sim_out();
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.drv.c1.connects", 2));  // as the stop wrote it
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Acceptance item 2 for a write: an answer with a wrong CRC is TIMEOUT
// NO_RESPONSE too (the driver cannot tell whether the write was applied),
// and is never sent again.
TEST_F(ModbusRtuOverTcpWrites, ABadCrcOnAWriteAnswerIsNoResponseAndNotResent) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 broken function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Test 42, the late answer of an abandoned write, as `rtu_over_tcp` meets
// it: d1's first write is answered 1 s late, after its 500 ms time-out. It
// is TIMEOUT NO_RESPONSE, and the time-out closes the connection, as on
// `tcp`, so the late answer meets a closed socket and is never read. The
// next write goes on a new connection and is answered OK by its own answer,
// and each write reached the device once. That a late write answer read on
// a kept line is not taken for the next write's is the unit test
// `RtuFrameState.AWritesAnswerIsItsEightByteEchoAndChecked`.
TEST_F(ModbusRtuOverTcpWrites,
       AWriteAnsweredLateIsNoResponseAndTheNextIsAnsweredOnANewConnection) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 delay 1000 function 6 times 1"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(closed_for("write time-out"));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return accepts_in(out) >= 2;
    })) << sim_out();
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(direct("d1.level", QUEUED), answered));
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.drv.c1.connects", 2));  // as the stop wrote it
    EXPECT_EQ(write_requests(sim_out()), 2U) << sim_out();
    EXPECT_EQ(sim("writes gw 1 holding 2"), "writes 2");
}

class ModbusRtuOverTcpCommands : public ModbusCommands {
protected:
    ModbusRtuOverTcpCommands() { use_rtu_over_tcp(); }
};

// The round trip of each write function over `rtu_over_tcp` (#106, r-3b):
// the driver's RTU request, the simulator's parse and echo, the driver's
// check of the echo. Functions 5 and 16 here, 15 below, and 6 in every
// test of ModbusRtuOverTcpWrites.
TEST_F(ModbusRtuOverTcpCommands, EachWriteFunctionIsWrittenOnTheWire) {
    writes_each_function();
}

TEST_F(ModbusRtuOverTcpCommands,
       ACoilOfADeviceWithoutFunction5IsWrittenWithFunction15) {
    writes_a_coil_with_function_15();
}

// --- rtu on a serial line (#106, slice r-3c) ------------------------------

class ModbusRtuWrites : public ModbusWrites {
protected:
    ModbusRtuWrites() { use_rtu(); }
};

// DI 7.3 and 8.9 on the line: d1's write is never answered. The DIRECT is
// TIMEOUT NO_RESPONSE, d1 is read again on the same port (a line has no
// connection to reset), and the write was sent once.
TEST_F(ModbusRtuWrites, AWriteTimeOutIsNoResponseAndIsNotResent) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 silent function 6 times 1"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// Acceptance item 2 for a write on the line: a wrong CRC on its answer is
// TIMEOUT NO_RESPONSE, and the write is never sent again.
TEST_F(ModbusRtuWrites, ABadCrcOnAWriteAnswerIsNoResponseAndNotResent) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 broken function 6"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(stops());
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
}

// In the simulator's output `out`: the late echo of the first write
// request (function 6), an answer written at least 600 ms after it, comes
// before the next request of any kind. That is the quiet time the line
// keeps after the write's time-out (DI 7.2): without it the next request,
// a poll, goes out at the time-out and meets the echo. Two writes in all.
bool late_echo_inside_the_quiet_time(const std::string& out) {
    constexpr int WRITE_FUNCTION = 6;
    constexpr std::int64_t LATE_NS = 600'000'000;
    std::vector<std::int64_t> writes;
    std::optional<std::int64_t> late;
    std::optional<std::int64_t> next;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::int64_t time_ns = 0;
        std::string name;
        int client = 0;
        int unit = 0;
        int function = 0;
        if (!(words >> kind >> time_ns >> name >> client)) {
            continue;
        }
        const bool after_the_first = !writes.empty();
        if (kind == "answer" && after_the_first && !late.has_value() &&
            time_ns >= writes.front() + LATE_NS) {
            late = time_ns;
        } else if (kind == "request" && words >> unit >> function) {
            if (after_the_first && !next.has_value()) {
                next = time_ns;
            }
            if (function == WRITE_FUNCTION) {
                writes.push_back(time_ns);
            }
        }
    }
    return writes.size() == 2 && late.has_value() && next.has_value() &&
           late.value_or(0) < next.value_or(0);
}

// A late answer to a write after its time-out, on the line (#106, r-3d;
// DI 7.2, annex A): with a turnaround of 500 ms the quiet time after the
// 500 ms write time-out lasts 501.75 ms, and d1's write is answered 650 ms
// after it was read, inside that quiet time. The first DIRECT is TIMEOUT
// NO_RESPONSE; the late echo is discarded, so the next write, of another
// value, is answered OK by its own echo, never taken for the late one's
// (which would be a mismatch); the port is kept, and each write was sent
// once.
TEST_F(ModbusRtuWrites, ALateAnswerToAWriteIsDiscardedAndTheNextIsItsOwn) {
    use_rtu("baud: 115200, parity: none, stop_bits: 1, turnaround: 500ms");
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 delay 650 function 6 times 1"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    std::uint64_t answered = 0;
    EXPECT_TRUE(answered_ok(direct("d1.level", QUEUED), answered));
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.drv.c1.connects", 1));  // as the stop wrote it
    EXPECT_EQ(write_requests(sim_out()), 2U) << sim_out();
    EXPECT_EQ(sim("writes gw 1 holding 2"), "writes 2");
    // The late echo came before any request after the write: inside the
    // quiet time, which is what this test is about.
    EXPECT_TRUE(late_echo_inside_the_quiet_time(sim_out())) << sim_out();
}

// The simulator stops reading its pty (DI 14 item 3; #106, r-3d, the
// lead's ruling A): d1's write, 8 bytes, waits in the pty, far below what
// any kernel's pty buffer holds, so the frame is taken whole. The DIRECT
// is TIMEOUT NO_RESPONSE after `write_timeout`, the port is kept (a line
// has no connection to reset), and the write was sent once. The simulator
// reads it when it reads again, and applies it: a frame on the line can
// still be executed after its time-out, as row 24 says of a frame a
// device's TCP stack acknowledged. A frame taken in part is a time-out
// too (ChannelEngine.APartialSendOnASerialLineIsATimeOut); a line that
// takes nothing reopens the port
// (ChannelEngine.ASendThatTakesNothingOnASerialLineReopensThePort).
TEST_F(ModbusRtuWrites, AWriteToALineNotReadIsNoResponseAndReadLate) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("listener gw stop_reading 5000"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return out.find("reading gw") != std::string_view::npos;
    }));
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.drv.c1.connects", 1));  // as the stop wrote it
    const std::string out = sim_out();
    EXPECT_EQ(write_requests(out), 1U) << out;
    EXPECT_EQ(sim("writes gw 1 holding 2"), "writes 1");
    // Read late: only after the simulator read again.
    const std::size_t resumed = out.find("reading gw");
    ASSERT_NE(resumed, std::string::npos) << out;
    EXPECT_EQ(write_requests(out.substr(0, resumed)), 0U) << out;
}

// A port that vanishes during a write (#106, r-3c): the simulator hangs
// the line up when d1's write arrives, as an adapter pulled out does,
// which needs root (TIOCVHANGUP): the CTest label `root`. The DIRECT is
// TIMEOUT NO_RESPONSE (the driver cannot tell whether it was applied), the
// write is never sent again, and the port is opened again by its path:
// d1 reads GOOD on the second open.
class ModbusRtuPortVanish : public ModbusRtuWrites {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test hangs up a pty and must run as root: sudo ctest "
               "--preset root";
        ModbusRtuWrites::SetUp();
    }
};

TEST_F(ModbusRtuPortVanish, AWriteWhosePortVanishesIsNoResponseAndReopened) {
    ASSERT_TRUE(start_writing(WRITE_TIMES_OUT));
    ASSERT_EQ(sim("fault gw 1 close function 6 times 1"), "ok");
    EXPECT_TRUE(no_response(direct("d1.level", WRITTEN)));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return out.find("vanished ") != std::string_view::npos;
    })) << sim_out();
    // The reopen as the simulator saw it, inside the rate limit's period of
    // the RS-485 record below (`connects` is written every 10 s, D-389).
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return out.find("opened ") != std::string_view::npos;  // reopened
    })) << sim_out();
    EXPECT_TRUE(reads("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(holds_int("sys.drv.c1.connects", 2));  // as the stop wrote it
    EXPECT_EQ(write_requests(sim_out()), 1U) << sim_out();
    // DI 11.3, 0.27: each open logs the port's RS-485 settings, a pty's
    // "not supported": the first open at once; the reopen, within the rate
    // limit's period, is held, and the stop counts it in the channel's
    // `driver-held-at-stop` record (DI 0.30, D-314).
    const std::string record =
        R"(MESSAGE_ID="driver-serial-rs485" CHANNEL="c1" PORT=")" +
        pty_path(1) +
        R"(" RS485="not supported" )"
        R"(ERRNO="ENOTTY: inappropriate ioctl for device" COUNT="1")";
    EXPECT_EQ(count_of(driver_err(), record), 1U) << driver_err();
    EXPECT_EQ(count_of(driver_err(),
                       R"(records held at the stop: serial port opened )"
                       R"(MESSAGE_ID="driver-held-at-stop" CHANNEL="c1" )"
                       R"(REASON="stop" KINDS="1" DEVICES="0" RECORDS="1" )"
                       R"(COUNT="1" EXCEPTIONS="0")"),
              1U)
        << driver_err();
}

class ModbusRtuCommands : public ModbusCommands {
protected:
    ModbusRtuCommands() { use_rtu(); }
};

// The round trip of each write function on the line: functions 5 and 16
// here, 15 below, and 6 in each test of ModbusRtuWrites.
TEST_F(ModbusRtuCommands, EachWriteFunctionIsWrittenOnTheWire) {
    writes_each_function();
}

TEST_F(ModbusRtuCommands,
       ACoilOfADeviceWithoutFunction5IsWrittenWithFunction15) {
    writes_a_coil_with_function_15();
}

// --- Writes and commands in every framing (#106, r-4) ---------------------
//
// Each is the body of the `tcp` test of the same name. Over `rtu_over_tcp`
// only: a write time-out's reset, a lost connection during a write, orders
// queued across a reconnect, and a gateway's answers to a write; on a line a
// write time-out reopens nothing (ModbusRtuWrites), and a port that vanishes is
// ModbusRtuPortVanish's.
// Tests 24 and 36 through a gateway: the other unit behind it keeps its
// value, state and identity across the write time-out's reconnect.
TEST_F(ModbusRtuOverTcpWrites,
       AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent) {
    write_timed_out_reset_not_resent();
}

TEST_F(ModbusRtuOverTcpWrites,
       AConnectionLostDuringAWriteIsNoResponseAndNotResent) {
    a_connection_lost_during_a_write_is_no_response_and_not_resent();
}

TEST_F(ModbusRtuOverTcpWrites,
       AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt) {
    order_queued_across_a_reconnect();
}

TEST_F(ModbusRtuOverTcpWrites, AnOrderQueuedWhileNoReconnectComesIsCommFail) {
    order_queued_with_no_reconnect();
}

TEST_F(ModbusRtuOverTcpWrites,
       AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection) {
    gateways_answer_to_a_write();
}

// Each exception to a write, in both framings.
TEST_F(ModbusRtuOverTcpCommands, EachExceptionToAWriteIsItsOutcomeAndSentOnce) {
    each_exception_to_a_write_is_its_outcome_and_sent_once();
}

TEST_F(ModbusRtuCommands, EachExceptionToAWriteIsItsOutcomeAndSentOnce) {
    each_exception_to_a_write_is_its_outcome_and_sent_once();
}

}  // namespace
}  // namespace scada::test::driver_it
