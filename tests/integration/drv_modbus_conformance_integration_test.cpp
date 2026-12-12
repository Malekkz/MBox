// The driver interface's conformance tests that depend on the Modbus
// protocol or its wire, run against scada-modbus-sim (DI 15; issue #105,
// slice e-2a-1; libs/scada-drv-modbus/conformance.md): the read functions,
// the exception answers to a read (DI annex A), a merged read split after
// an illegal address (test 11), demotion and recovery (test 15), a lost and
// a refused connection (test 16), and busy and gateway answers (test 19).
// The simulator is driven through its control socket, never by the driver.

#include "drv_modbus_fixture.h"

#include "driver_fixture.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

// Device states (DI 3.5).
constexpr std::int64_t CONNECTING = 1;
constexpr std::int64_t RUNNING = 3;
constexpr std::int64_t DEMOTED = 4;
constexpr std::int64_t REFUSING = 6;
// What the simulator holds at unit 2, holding register 1.
constexpr std::int64_t UNIT_2_VALUE = 7;

// A point `name` on `table` at `reg`, in the 200 ms poll group; a
// register gets type uint16.
std::string point(std::string_view name, std::string_view table, int reg) {
    std::string text = "          - { name: ";
    text += name;
    text += ", poll_group: fast, address: { table: ";
    text += table;
    text += ", register: ";
    text += std::to_string(reg);
    if (table == "holding" || table == "input") {
        text += ", type: uint16";
    }
    text += " } }\n";
    return text;
}

// Device `name` of unit `unit` with the device keys `keys` (lines at the
// device's indent, may be empty) and `points` (point() lines).
std::string device(std::string_view name, int unit, std::string_view keys,
                   std::initializer_list<std::string> points) {
    std::string text = "      - name: ";
    text += name;
    text += "\n        unit_id: ";
    text += std::to_string(unit);
    text += "\n";
    text += keys;
    text += "        points:\n";
    for (const std::string& line : points) {
        text += line;
    }
    return text;
}

// The tcp channel c1 at `port`, reconnecting within 100 to 400 ms, with
// `devices` (device() texts).
std::string tree(std::uint16_t port,
                 std::initializer_list<std::string> devices) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, host: 127.0.0.1, port: " +
        std::to_string(port) +
        ", reconnect: { min: 100ms, max: 400ms } }\n"
        "    devices:\n";
    for (const std::string& one : devices) {
        text += one;
    }
    return text;
}

// The keys of a device that fails fast: a 200 ms time-out, no retries,
// demoted after 2 failures and probed after 1 s.
constexpr std::string_view FAILS_FAST =
    "        timeout: 200ms\n"
    "        retries: 0\n"
    "        demote_after: 2\n"
    "        backoff: 1s\n";

// d1 (unit 1, holding 1: SIM_VALUE) and d2 (unit 2, holding 1:
// UNIT_2_VALUE), each with the keys `keys`.
std::string two_units(std::uint16_t port, std::string_view keys) {
    return tree(port, {device("d1", 1, keys, {point("p", "holding", 1)}),
                       device("d2", 2, keys, {point("p", "holding", 1)})});
}

// The simulator's map lines of unit 2 of listener gw.
constexpr std::string_view UNIT_2 = "device gw 2\nset gw 2 holding 1 7\n";

std::int64_t as_int(const scada_value& value) {
    return std::bit_cast<std::int64_t>(value.value);
}

// One `request` line of the simulator: its time (ns, CLOCK_MONOTONIC),
// unit, function, address and quantity.
struct Request {
    std::int64_t time_ns = 0;
    int unit = 0;
    int function = 0;
    int address = 0;
    int quantity = 0;
};

std::vector<Request> requests_in(const std::string& out) {
    std::vector<Request> found;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string name;
        std::string client;
        Request request;
        if (words >> kind >> request.time_ns >> name >> client >>
                request.unit >> request.function >> request.address >>
                request.quantity &&
            kind == "request") {
            found.push_back(request);
        }
    }
    return found;
}

// The requests to `unit` in the simulator's output `out`.
std::vector<Request> requests_to(const std::string& out, int unit) {
    std::vector<Request> found = requests_in(out);
    std::erase_if(
        found, [unit](const Request& request) { return request.unit != unit; });
    return found;
}

std::size_t unit_requests(const std::string& out, int unit) {
    return requests_to(out, unit).size();
}

// The functions of the requests to `unit` in `out`, each once, in order.
std::vector<int> functions_of(const std::string& out, int unit) {
    std::vector<int> functions;
    for (const Request& request : requests_to(out, unit)) {
        functions.push_back(request.function);
    }
    std::sort(functions.begin(), functions.end());
    functions.erase(std::unique(functions.begin(), functions.end()),
                    functions.end());
    return functions;
}

// The requests to `unit` in `out` of `quantity` values.
std::size_t requests_of(const std::string& out, int unit, int quantity) {
    std::size_t count = 0;
    for (const Request& request : requests_to(out, unit)) {
        if (request.quantity == quantity) {
            ++count;
        }
    }
    return count;
}

// The gaps of at least `least_ns` between two requests to `unit` in `out`.
std::size_t gaps_of_at_least(const std::string& out, int unit,
                             std::int64_t least_ns) {
    const std::vector<Request> requests = requests_to(out, unit);
    std::size_t gaps = 0;
    for (std::size_t i = 1; i < requests.size(); ++i) {
        if (requests[i].time_ns - requests[i - 1].time_ns >= least_ns) {
            ++gaps;
        }
    }
    return gaps;
}

class ModbusConformance : public ModbusProcess {
protected:
    // scada-tagd with d1.p and d2.p of c1, the simulator with unit 2 and
    // the map lines `more`, the tree `yaml_of(port)` active and the driver
    // running. False (with a failure) if any of it did not happen.
    template <class Tree>
    bool run(const Tree& yaml_of, std::string_view more = {},
             const std::vector<std::string>& tags = {"d1.p", "d2.p"},
             const std::vector<std::string>& bool_tags = {}) {
        start_tagd({{.name = "c1", .tags = tags, .bool_tags = bool_tags}});
        const std::vector<std::uint16_t> ports =
            start_listeners({"gw"}, std::string(UNIT_2) + std::string(more));
        if (ports.size() != 1) {
            ADD_FAILURE() << "no simulator";
            return false;
        }
        activate(yaml_of(ports.front()));
        std::optional<ChildProcess> started =
            start_driver({"--store", store().string()});
        if (!started.has_value()) {
            ADD_FAILURE() << "no driver";
            return false;
        }
        driver_.emplace(std::move(*started));
        if (!logs(*driver_, R"(MESSAGE_ID="driver-running")")) {
            ADD_FAILURE() << driver_->err();
            return false;
        }
        observe();
        return true;
    }

    // The INT64 or UINT64 tag `name` reaches `expected`, GOOD.
    ::testing::AssertionResult reaches(const std::string& name,
                                       std::int64_t expected) {
        if (eventually(handle(name), [expected](const scada_value& value) {
                return value.quality == SCADA_QUALITY_GOOD &&
                       as_int(value) == expected;
            })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " is " << as_int(read(handle(name))) << ", not "
               << expected << "\n"
               << driver_err();
    }

    // The UINT64 counter `name` reaches at least `least`, GOOD.
    ::testing::AssertionResult counts(const std::string& name,
                                      std::int64_t least) {
        if (eventually(handle(name), [least](const scada_value& value) {
                return value.quality == SCADA_QUALITY_GOOD &&
                       as_int(value) >= least;
            })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " is " << as_int(read(handle(name))) << ", under "
               << least;
    }

    // `name` reads GOOD with `value`.
    ::testing::AssertionResult good(const std::string& name,
                                    std::int64_t value) {
        if (eventually(handle(name), [value](const scada_value& read_value) {
                return good_with(read_value, value);
            })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " is not GOOD " << value << "\n"
               << driver_err();
    }

    // `name` reads BAD with COMM_FAIL and keeps `value`.
    ::testing::AssertionResult failed_keeping(const std::string& name,
                                              std::int64_t value) {
        if (eventually(handle(name), [value](const scada_value& read_value) {
                return comm_fail(read_value) && as_int(read_value) == value;
            })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " is not COMM_FAIL " << value << "\n"
               << driver_err();
    }

    // `name` reads BAD with exactly the flags `flags`, keeping `value`.
    ::testing::AssertionResult bad_with(const std::string& name,
                                        std::uint16_t flags,
                                        std::int64_t value) {
        if (eventually(
                handle(name), [flags, value](const scada_value& read_value) {
                    return holds(read_value, SCADA_QUALITY_BAD, flags, value);
                })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << ": "
               << holds(read(handle(name)), SCADA_QUALITY_BAD, flags, value)
                      .message();
    }

    // Each tag of `tags` reads GOOD with its value.
    ::testing::AssertionResult all_good(
        std::initializer_list<std::pair<std::string, std::int64_t>> tags) {
        for (const auto& [name, value] : tags) {
            if (const ::testing::AssertionResult one = good(name, value);
                !one) {
                return one;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // After the control command `fault`, d2.p is COMM_FAIL and d2 DEMOTED
    // while d1.p stays GOOD; after `clear gw 2`, d2 reads GOOD and RUNNING
    // again.
    ::testing::AssertionResult unit_2_demoted_alone(const std::string& fault) {
        if (const std::string reply = sim(fault); reply != "ok") {
            return ::testing::AssertionFailure() << fault << ": " << reply;
        }
        ::testing::AssertionResult step = failed_keeping("d2.p", UNIT_2_VALUE);
        if (step) {
            step = reaches("sys.dev.d2.state", DEMOTED);
        }
        if (step) {
            step = good("d1.p", SIM_VALUE);
        }
        if (!step) {
            return step << " (" << fault << ")";
        }
        if (const std::string reply = sim("clear gw 2"); reply != "ok") {
            return ::testing::AssertionFailure() << "clear: " << reply;
        }
        step = good("d2.p", UNIT_2_VALUE);
        return step ? reaches("sys.dev.d2.state", RUNNING) : step;
    }

    // Stops the driver: a clean exit.
    ::testing::AssertionResult stops() {
        return driver_.has_value() ? stops_cleanly(*driver_)
                                   : ::testing::AssertionFailure();
    }

    [[nodiscard]] std::string driver_err() const {
        return driver_.has_value() ? driver_->err() : std::string();
    }

private:
    std::optional<ChildProcess> driver_;
};

// --- Read functions ---------------------------------------------------------

// Functions 1 to 4 read their tables: a coil, a discrete input, a holding
// and an input register of one device, each GOOD with the simulator's value
// and each read by its own function (DI annex A, issue #105).
TEST_F(ModbusConformance, EachReadFunctionReadsItsTable) {
    constexpr std::int64_t INPUT_VALUE = 1234;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d1", 1, "",
                        {point("c", "coil", 5), point("d", "discrete", 6),
                         point("p", "holding", 1), point("i", "input", 7)})});
        },
        "set gw 1 coil 5 1\nset gw 1 discrete 6 1\nset gw 1 input 7 1234\n",
        {"d1.p", "d1.i"}, {"d1.c", "d1.d"}));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE},
                          {"d1.i", INPUT_VALUE},
                          {"d1.c", 1},
                          {"d1.d", 1}}));
    EXPECT_TRUE(stops());
    EXPECT_EQ(functions_of(sim_out(), 1), (std::vector<int>{1, 2, 3, 4}))
        << sim_out();
}

// --- Exception codes of a read (DI annex A) ---------------------------------

// Test 11 and exception 02: holding registers 1 to 3 are planned as one
// read; the device has no register 2 and refuses the read as an illegal
// address. The driver reads the split form once: points 1 and 3 GOOD,
// point 2 ABSENT (BAD, NOT_INIT, never read) and counted; the merged read
// is never sent again on the connection (6.3, annex A), and nothing is
// demoted.
TEST_F(ModbusConformance, AnIllegalAddressSplitsAMergedReadOnce) {
    constexpr std::int64_t FIRST = 5;
    constexpr std::int64_t THIRD = 6;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(port, {device("d3", 3, "",
                                      {point("a", "holding", 1),
                                       point("b", "holding", 2),
                                       point("c", "holding", 3)})});
        },
        "device gw 3 gap illegal\nset gw 3 holding 1 5\n"
        "set gw 3 holding 3 6\n",
        {"d3.a", "d3.b", "d3.c"}));
    EXPECT_TRUE(good("d3.a", FIRST));
    EXPECT_TRUE(good("d3.c", THIRD));
    EXPECT_TRUE(
        bad_with("d3.b", SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 0));
    EXPECT_TRUE(reaches("sys.dev.d3.points_absent", 1));
    // Several polls after the split, of the 200 ms group.
    EXPECT_TRUE(counts("sys.dev.d3.requests", 10));
    EXPECT_TRUE(reaches("sys.dev.d3.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_EQ(requests_of(sim_out(), 3, 3), 1U) << sim_out();
}

// Exceptions 01 (illegal function) and 03 (illegal value) on a read: the
// request's points are ABSENT, the device's other points are read, and
// nothing is demoted.
TEST_F(ModbusConformance, IllegalFunctionAndIllegalValueAreAbsent) {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port, {device("d1", 1, FAILS_FAST,
                              {point("p", "holding", 1), point("i", "input", 7),
                               point("c", "coil", 5)})});
        },
        "fault gw 1 exception 1 function 4\n"
        "fault gw 1 exception 3 function 1\n",
        {"d1.p", "d1.i"}, {"d1.c"}));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    const std::uint16_t never_read =
        SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME;
    EXPECT_TRUE(bad_with("d1.i", never_read, 0));
    EXPECT_TRUE(bad_with("d1.c", never_read, 0));
    EXPECT_TRUE(reaches("sys.dev.d1.points_absent", 2));
    EXPECT_TRUE(counts("sys.dev.d1.requests", 10));
    EXPECT_TRUE(reaches("sys.dev.d1.state", RUNNING));
    EXPECT_TRUE(stops());
}

// Exception 04 (server failure) on every read: DEVICE_INVALID, BAD without
// COMM_FAIL, the device's other unit read as before; once the fault is
// cleared the point reads GOOD again (annex A; #364 part 1, D-278), well
// within the full poll period (10 s) that would make the device REFUSING.
TEST_F(ModbusConformance, AServerFailureIsInvalidWithoutCommFail) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("fault gw 1 exception 4"), "ok");
    EXPECT_TRUE(bad_with("d1.p", SCADA_FLAG_LOCAL_TIME, SIM_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d1.last_status", 4));
    EXPECT_TRUE(counts("sys.dev.d1.invalid", 1));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
}

// DI 3.5, 7.4 (0.19; the owner's ruling on #364, D-278): exception 04 on
// every read for a full poll period (one group of 200 ms here) makes d1
// REFUSING, its point BAD without COMM_FAIL, while d2 reads on; once the
// fault is cleared a probe recovers d1 through INITIALISING to RUNNING.
TEST_F(ModbusConformance, AFullPeriodOfServerFailuresIsRefusing) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        std::string text = two_units(port, FAILS_FAST);
        const std::string reconnect = "reconnect: { min: 100ms, max: 400ms }";
        text.replace(text.find(reconnect), reconnect.size(),
                     reconnect +
                         ", poll_groups: { fast: { period: 200ms, "
                         "priority: 1 } }");
        return text;
    }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("fault gw 1 exception 4"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d1.state", REFUSING));
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags & SCADA_FLAG_COMM_FAIL) == 0;
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d1.state", RUNNING));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
}

// Any other exception code (08, memory parity error) on a read:
// DEVICE_INVALID, BAD without COMM_FAIL, counted as an exception and an
// invalid sample; never demoted (annex A; D-278).
TEST_F(ModbusConformance, AnotherExceptionCodeIsInvalidAndCounted) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("fault gw 1 exception 8"), "ok");
    EXPECT_TRUE(bad_with("d1.p", SCADA_FLAG_LOCAL_TIME, SIM_VALUE));
    EXPECT_TRUE(counts("sys.dev.d1.exceptions", 3));
    EXPECT_TRUE(counts("sys.dev.d1.invalid", 3));
    EXPECT_TRUE(reaches("sys.dev.d1.last_status", 8));
    EXPECT_EQ(as_int(read(handle("sys.dev.d1.state"))), RUNNING);
    EXPECT_TRUE(stops());
}

// Test 19 and exception 06: a busy answer gives no sample and never
// demotes, however often it comes; it is counted as a refusal.
TEST_F(ModbusConformance, ABusyAnswerNeverDemotes) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("fault gw 1 exception 6"), "ok");
    // Far more busy answers than demote_after (2).
    EXPECT_TRUE(counts("sys.dev.d1.refusals", 10));
    const scada_value state = read(handle("sys.dev.d1.state"));
    EXPECT_EQ(as_int(state), RUNNING);
    EXPECT_FALSE(comm_fail(read(handle("d1.p"))));
    EXPECT_TRUE(stops());
}

// Test 19 with exceptions 0A and 0B: a gateway that cannot reach unit 2
// (path unavailable, then target failed to respond) demotes that unit
// only, COMM_FAIL; unit 1 stays GOOD and the connection is kept. Each
// time, clearing the fault recovers the unit at its next probe.
TEST_F(ModbusConformance, AGatewayWithoutARouteDemotesThatUnitOnly) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(unit_2_demoted_alone("fault gw 2 exception 10"));
    EXPECT_TRUE(unit_2_demoted_alone("fault gw 2 exception 11"));
    EXPECT_TRUE(reaches("sys.drv.c1.connects", 1));
    EXPECT_TRUE(stops());
}

// --- Failure handling -------------------------------------------------------

// Test 15: a silent unit 2 behind the gateway is demoted after
// demote_after (2) time-outs, COMM_FAIL, while unit 1 stays GOOD on the
// same connection; it is probed at its back-off, each probe at least 1 s
// after the one before (doubling); once it answers it recovers.
TEST_F(ModbusConformance, ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("fault gw 2 silent"), "ok");
    EXPECT_TRUE(failed_keeping("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d2.state", DEMOTED));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    // Two probes after the demotion, as the simulator saw them.
    const std::size_t demoted_at = unit_requests(sim_out(), 2);
    EXPECT_TRUE(sim_says([demoted_at](std::string_view out) {
        return unit_requests(std::string(out), 2) >= demoted_at + 2;
    }));
    ASSERT_EQ(sim("clear gw 2"), "ok");
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d2.state", RUNNING));
    EXPECT_TRUE(reaches("sys.drv.c1.connects", 1));
    EXPECT_TRUE(stops());
    // The probes: requests to unit 2 at least 1 s apart while demoted.
    constexpr std::int64_t BACKOFF_NS = 1'000'000'000;
    EXPECT_GE(gaps_of_at_least(sim_out(), 2, BACKOFF_NS), 2U) << sim_out();
}

// Test 15: time-outs within startup_grace do not count. A unit silent from
// the start, with a grace of 10 s, times out several times and is still
// INITIALISING, not demoted; it is demoted only after the grace.
TEST_F(ModbusConformance, TimeOutsWithinTheStartupGraceDoNotCount) {
    constexpr std::int64_t INITIALISING = 2;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port, {device("d1", 1, FAILS_FAST, {point("p", "holding", 1)}),
                       device("d2", 2,
                              std::string(FAILS_FAST) +
                                  "        startup_grace: 10s\n",
                              {point("p", "holding", 1)})});
        },
        "fault gw 2 silent\n"));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(counts("sys.dev.d2.timeouts", 3));
    EXPECT_EQ(as_int(read(handle("sys.dev.d2.state"))), INITIALISING);
    EXPECT_TRUE(reaches("sys.dev.d2.state", DEMOTED));
    EXPECT_TRUE(stops());
}

// Test 16: a lost connection sets every device of the channel BAD with
// COMM_FAIL, keeping their values; while the gateway refuses connections
// each device is CONNECTING with COMM_FAIL and the refusals are counted;
// once it accepts again both read GOOD.
TEST_F(ModbusConformance,
       ALostConnectionFailsEveryDeviceAndARefusedOneIsConnecting) {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("listener gw refuse"), "ok");
    ASSERT_EQ(sim("listener gw close"), "ok");
    EXPECT_TRUE(failed_keeping("d1.p", SIM_VALUE));
    EXPECT_TRUE(failed_keeping("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d1.state", CONNECTING));
    EXPECT_TRUE(reaches("sys.dev.d2.state", CONNECTING));
    EXPECT_TRUE(counts("sys.drv.c1.refused_connects", 1));
    ASSERT_EQ(sim("listener gw accept"), "ok");
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(counts("sys.drv.c1.connects", 2));
    EXPECT_TRUE(stops());
}

}  // namespace
}  // namespace scada::test::driver_it
