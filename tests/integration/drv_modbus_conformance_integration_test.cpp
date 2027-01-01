// The driver interface's conformance tests that depend on the Modbus
// protocol or its wire, run against scada-modbus-sim (DI 15; issue #105,
// slice e-2a-1; libs/scada-drv-modbus/conformance.md): the read functions,
// the exception answers to a read (DI annex A), a merged read split after
// an illegal address (test 11), demotion and recovery (test 15), a lost and
// a refused connection (test 16), busy and gateway answers, a sentinel-only
// answer and a health rule (test 19), devices sharing a unit id (test 15),
// and one dead unit behind a gateway of 5 and 20 (test 35, slice e-2a-2b).
// The simulator is driven through its control socket, never by the driver.

#include "drv_modbus_fixture.h"

#include "driver_fixture.h"
#include "requester.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/block_merging.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <ctime>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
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

// A point `name` on `table` at `reg`, in poll group `group` (the 200 ms
// `fast` by default); a register gets type uint16.
std::string point(std::string_view name, std::string_view table, int reg,
                  std::string_view group = "fast") {
    std::string text = "          - { name: ";
    text += name;
    text += ", poll_group: ";
    text += group;
    text += ", address: { table: ";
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

// The channel c1 of `type` at `port`, reconnecting within 100 to 400 ms,
// with `devices` (device() texts).
std::string tree(std::uint16_t port, std::initializer_list<std::string> devices,
                 std::string_view type = "tcp") {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: " +
        std::string(type) + ", host: 127.0.0.1, port: " + std::to_string(port) +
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
// connection (client), unit, function, address and quantity.
struct Request {
    std::int64_t time_ns = 0;
    int client = 0;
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
        Request request;
        if (words >> kind >> request.time_ns >> name >> request.client >>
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

// The connections the simulator accepted in `out`: the driver's connects
// as the simulator saw them, which a test can wait on at once where the
// driver's `connects` is written every 10 s (D-389).
std::size_t accepts(std::string_view out) {
    std::size_t count = 0;
    for (std::size_t at = out.find("accepted "); at != std::string_view::npos;
         at = out.find("accepted ", at + 1)) {
        if (at == 0 || out[at - 1] == '\n') {
            ++count;
        }
    }
    return count;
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
    // The bodies of the tests that run in every framing (#106, r-4): the
    // `tcp` tests of the same names call them, as do ModbusRtuOverTcp's
    // and ModbusRtu's. Each tree names its channel `type: tcp`, which
    // activate() gives the fixture's framing.
    void an_illegal_address_splits_a_merged_read_once();
    void illegal_function_and_illegal_value_are_absent();
    void a_server_failure_is_invalid_without_comm_fail();
    void a_full_period_of_server_failures_is_refusing();
    void another_exception_code_is_invalid_and_counted();
    void a_busy_answer_never_demotes();
    void silent_unit_demoted_probed_recovers();
    void devices_sharing_a_unit_id();
    void a_gateway_without_a_route_demotes_that_unit_only();
    void lost_and_refused_connection();
    void no_two_requests_to_a_device_are_closer_than_its_interval();
    void lost_side_effect_read_not_retried();
    void broken_side_effect_answer_is_lost();
    void a_silent_target_loses_a_side_effect_read();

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
        activate(yaml_of(ports.front()), sources_);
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

    // After `stops()`: the counter `name` ended at `least` or more. The stop
    // writes every counter at once, where a running driver writes them every
    // 10 s (DI 11.1, D-389), so a test that needs only the final count reads
    // it here rather than wait. Once the driver is gone its tags are
    // OWNER_DOWN, so the value alone is read.
    ::testing::AssertionResult finally_counts(const std::string& name,
                                              std::int64_t least) {
        const std::int64_t value = as_int(read(handle(name)));
        if (value >= least) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " ended at " << value << ", under " << least;
    }

    // After `stops()`: the counter `name` ended at exactly `expected`; as
    // `finally_counts`.
    ::testing::AssertionResult finally_reaches(const std::string& name,
                                               std::int64_t expected) {
        const std::int64_t value = as_int(read(handle(name)));
        if (value == expected) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << name << " ended at " << value << ", not " << expected;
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

    // Functions 1 to 4 read their tables: a coil, a discrete input, a
    // holding and an input register of one device, each GOOD with the
    // simulator's value and each read by its own function, in the
    // channel_type()'s framing.
    void reads_each_table() {
        constexpr std::int64_t INPUT_VALUE = 1234;
        ASSERT_TRUE(run(
            [this](std::uint16_t port) {
                return tree(
                    port,
                    {device(
                        "d1", 1, "",
                        {point("c", "coil", 5), point("d", "discrete", 6),
                         point("p", "holding", 1), point("i", "input", 7)})},
                    channel_type());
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

    // Stops the driver: a clean exit.
    ::testing::AssertionResult stops() {
        return driver_.has_value() ? stops_cleanly(*driver_)
                                   : ::testing::AssertionFailure();
    }

    // The driver logged `record`.
    ::testing::AssertionResult driver_logs(std::string_view record) {
        return driver_.has_value() ? logs(*driver_, record)
                                   : ::testing::AssertionFailure();
    }

    [[nodiscard]] std::string driver_err() const {
        return driver_.has_value() ? driver_->err() : std::string();
    }

    // The command sources of the next `run`'s version (with a requester).
    void use_sources(std::vector<std::string> sources) {
        sources_ = std::move(sources);
    }

private:
    std::optional<ChildProcess> driver_;
    std::vector<std::string> sources_;
};

// --- Read functions ---------------------------------------------------------

// Functions 1 to 4 read their tables: a coil, a discrete input, a holding
// and an input register of one device, each GOOD with the simulator's value
// and each read by its own function (DI annex A, issue #105).
TEST_F(ModbusConformance, EachReadFunctionReadsItsTable) {
    reads_each_table();
}

// --- Exception codes of a read (DI annex A) ---------------------------------

// Test 11 and exception 02: holding registers 1 to 3 are planned as one
// read; the device has no register 2 and refuses the read as an illegal
// address. The driver reads the split form once: points 1 and 3 GOOD,
// point 2 ABSENT (BAD, NOT_INIT, never read) and counted; the merged read
// is never sent again on the connection (6.3, annex A), and nothing is
// demoted.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::an_illegal_address_splits_a_merged_read_once() {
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
    // Several polls after the split, of the 200 ms group, as the simulator
    // saw them (the counters are written every 10 s, D-389).
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), 3) >= 10;
    })) << sim_out();
    EXPECT_TRUE(reaches("sys.dev.d3.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d3.requests", 10));
    EXPECT_EQ(requests_of(sim_out(), 3, 3), 1U) << sim_out();
}

TEST_F(ModbusConformance, AnIllegalAddressSplitsAMergedReadOnce) {
    an_illegal_address_splits_a_merged_read_once();
}

// Exceptions 01 (illegal function) and 03 (illegal value) on a read: the
// request's points are ABSENT, the device's other points are read, and
// nothing is demoted.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::illegal_function_and_illegal_value_are_absent() {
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
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), 1) >= 10;
    })) << sim_out();
    EXPECT_TRUE(reaches("sys.dev.d1.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.requests", 10));
}

TEST_F(ModbusConformance, IllegalFunctionAndIllegalValueAreAbsent) {
    illegal_function_and_illegal_value_are_absent();
}

// Exception 04 (server failure) on every read: DEVICE_INVALID, BAD without
// COMM_FAIL, the device's other unit read as before; once the fault is
// cleared the point reads GOOD again (annex A; #364 part 1, D-278), well
// within the full poll period (10 s) that would make the device REFUSING.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::a_server_failure_is_invalid_without_comm_fail() {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("fault gw 1 exception 4"), "ok");
    EXPECT_TRUE(bad_with("d1.p", SCADA_FLAG_LOCAL_TIME, SIM_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d1.last_status", 4));
    // Not demoted, as for 08, and not yet REFUSING: that takes a full poll
    // period (the next test).
    EXPECT_EQ(as_int(read(handle("sys.dev.d1.state"))), RUNNING);
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.invalid", 1));
}

TEST_F(ModbusConformance, AServerFailureIsInvalidWithoutCommFail) {
    a_server_failure_is_invalid_without_comm_fail();
}

// DI 3.5, 7.4 (0.19; the owner's ruling on #364, D-278): exception 04 on
// every read for a full poll period (one group of 200 ms here) makes d1
// REFUSING, its point BAD without COMM_FAIL, while d2 reads on; once the
// fault is cleared a probe recovers d1 through INITIALISING to RUNNING.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::a_full_period_of_server_failures_is_refusing() {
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
    // 04 has its code's record too, beside REFUSING's (DI 0.28, D-306).
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-device-exception" )"
                            R"(CHANNEL="c1" DEVICE="d1" CODE="04" COUNT=")"));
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

TEST_F(ModbusConformance, AFullPeriodOfServerFailuresIsRefusing) {
    a_full_period_of_server_failures_is_refusing();
}

// Any other exception code (08, memory parity error) on a read:
// DEVICE_INVALID, BAD without COMM_FAIL, counted as an exception and an
// invalid sample; never demoted (annex A; D-278).
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::another_exception_code_is_invalid_and_counted() {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    const std::size_t before = unit_requests(sim_out(), 1);
    ASSERT_EQ(sim("fault gw 1 exception 8"), "ok");
    EXPECT_TRUE(bad_with("d1.p", SCADA_FLAG_LOCAL_TIME, SIM_VALUE));
    // Three answers with 08, as the simulator saw them (D-389).
    EXPECT_TRUE(sim_says([before](std::string_view out) {
        return unit_requests(std::string(out), 1) >= before + 4;
    })) << sim_out();
    EXPECT_TRUE(reaches("sys.dev.d1.last_status", 8));
    EXPECT_EQ(as_int(read(handle("sys.dev.d1.state"))), RUNNING);
    // Its code's record (11.3; DI 0.28, D-306).
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-device-exception" )"
                            R"(CHANNEL="c1" DEVICE="d1" CODE="08" COUNT=")"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.exceptions", 3));
    EXPECT_TRUE(finally_counts("sys.dev.d1.invalid", 3));
}

TEST_F(ModbusConformance, AnotherExceptionCodeIsInvalidAndCounted) {
    another_exception_code_is_invalid_and_counted();
}

// Test 19 and exception 06: a busy answer gives no sample and never
// demotes, however often it comes; it is counted as a refusal.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::a_busy_answer_never_demotes() {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    const std::size_t before = unit_requests(sim_out(), 1);
    ASSERT_EQ(sim("fault gw 1 exception 6"), "ok");
    // Far more busy answers than demote_after (2), as the simulator saw
    // them (D-389).
    EXPECT_TRUE(sim_says([before](std::string_view out) {
        return unit_requests(std::string(out), 1) >= before + 11;
    })) << sim_out();
    const scada_value state = read(handle("sys.dev.d1.state"));
    EXPECT_EQ(as_int(state), RUNNING);
    EXPECT_FALSE(comm_fail(read(handle("d1.p"))));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.refusals", 10));
}

TEST_F(ModbusConformance, ABusyAnswerNeverDemotes) {
    a_busy_answer_never_demotes();
}

// Test 19 with exceptions 0A and 0B: a gateway that cannot reach unit 2
// (path unavailable, then target failed to respond) demotes that unit
// only, COMM_FAIL; unit 1 stays GOOD and the connection is kept. Each
// time, clearing the fault recovers the unit at its next probe.
void ModbusConformance::a_gateway_without_a_route_demotes_that_unit_only() {
    ASSERT_TRUE(
        run([](std::uint16_t port) { return two_units(port, FAILS_FAST); }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(unit_2_demoted_alone("fault gw 2 exception 10"));
    EXPECT_TRUE(unit_2_demoted_alone("fault gw 2 exception 11"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

TEST_F(ModbusConformance, AGatewayWithoutARouteDemotesThatUnitOnly) {
    a_gateway_without_a_route_demotes_that_unit_only();
}

// --- Failure handling -------------------------------------------------------

// Test 15: a silent unit 2 behind the gateway is demoted after
// demote_after (2) time-outs, COMM_FAIL, while unit 1 stays GOOD on the
// same connection; it is probed at its back-off, each probe at least 1 s
// after the one before (doubling); once it answers it recovers.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::silent_unit_demoted_probed_recovers() {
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
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
    // The probes: requests to unit 2 at least 1 s apart while demoted.
    constexpr std::int64_t BACKOFF_NS = 1'000'000'000;
    EXPECT_GE(gaps_of_at_least(sim_out(), 2, BACKOFF_NS), 2U) << sim_out();
}

TEST_F(ModbusConformance, ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers) {
    silent_unit_demoted_probed_recovers();
}

// Test 15: time-outs within startup_grace do not count. A unit silent from
// the start, with a grace of 15 s, times out several times and is still
// INITIALISING, not demoted; it is demoted only after the grace. Three
// time-outs of 200 ms on the 200 ms group take about 1 s, seen in the
// simulator's log (the counter is written every 10 s, D-389): the read of
// the state has about 14 s of margin before the grace ends, for a loaded
// machine (the review of PR 370; 10 s left about 8 s).
TEST_F(ModbusConformance, TimeOutsWithinTheStartupGraceDoNotCount) {
    constexpr std::int64_t INITIALISING = 2;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port, {device("d1", 1, FAILS_FAST, {point("p", "holding", 1)}),
                       device("d2", 2,
                              std::string(FAILS_FAST) +
                                  "        startup_grace: 15s\n",
                              {point("p", "holding", 1)})});
        },
        "fault gw 2 silent\n"));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    // The fourth request is sent once the third has timed out.
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), 2) >= 4;
    })) << sim_out();
    EXPECT_EQ(as_int(read(handle("sys.dev.d2.state"))), INITIALISING);
    EXPECT_TRUE(reaches("sys.dev.d2.state", DEMOTED));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d2.timeouts", 3));
}

// Test 16: a lost connection sets every device of the channel BAD with
// COMM_FAIL, keeping their values; while the gateway refuses connections
// each device is CONNECTING with COMM_FAIL and the refusals are counted;
// once it accepts again both read GOOD.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::lost_and_refused_connection() {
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
    // A connect refused, as the driver logged it (11.3; D-389: the counter
    // is checked after the stop).
    EXPECT_TRUE(
        driver_logs(R"(MESSAGE_ID="driver-connection-refused" CHANNEL="c1")"));
    ASSERT_EQ(sim("listener gw accept"), "ok");
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(stops());
    // The counters, as the stop wrote them (D-389).
    EXPECT_TRUE(finally_counts("sys.drv.c1.refused_connects", 1));
    EXPECT_TRUE(finally_counts("sys.drv.c1.connects", 2));
}

TEST_F(ModbusConformance,
       ALostConnectionFailsEveryDeviceAndARefusedOneIsConnecting) {
    lost_and_refused_connection();
}

// The time of the first request of each client in `out`, in client order.
std::vector<std::int64_t> first_requests(const std::string& out) {
    std::vector<std::int64_t> firsts;
    int last_client = 0;
    for (const Request& request : requests_in(out)) {
        if (request.client > last_client) {
            last_client = request.client;
            firsts.push_back(request.time_ns);
        }
    }
    return firsts;
}

// The time of the last `closed` line in `out`, or 0.
std::int64_t last_close(const std::string& out) {
    std::istringstream lines(out);
    std::string line;
    std::int64_t last = 0;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::int64_t time_ns = 0;
        if (words >> kind >> time_ns && kind == "closed") {
            last = time_ns;
        }
    }
    return last;
}

// Test 16: the reconnect back-off resets after the first valid answer, not
// after a connect (7.3). The channel reconnects within 100 ms to 5 s; its
// devices time out after 200 ms and are never demoted here.
// - While the gateway accepts connections but answers nothing, each
//   connection is lost to time-outs and the gaps between connections grow:
//   the seventh comes at least 1.6 s after the sixth (a back-off that reset
//   at each connect would keep them near 100 ms plus the time-outs).
// - Once a connection has answered, a close is followed by a connection
//   within 2.5 s, where a back-off that did not reset would wait 5 s. This
//   is one of the two upper bounds of the suite (D-281): its margin is 25
//   times the 100 ms it expects.
TEST_F(ModbusConformance, TheReconnectBackOffResetsOnlyAfterAnAnswer) {
    constexpr std::string_view NEVER_DEMOTED =
        "        timeout: 200ms\n"
        "        retries: 0\n"
        "        demote_after: 100\n";
    constexpr std::size_t CONNECTIONS = 7;
    constexpr std::int64_t GROWN_NS = 1'600'000'000;
    constexpr std::int64_t RESET_WITHIN_NS = 2'500'000'000;
    ASSERT_TRUE(run([NEVER_DEMOTED](std::uint16_t port) {
        std::string text = two_units(port, NEVER_DEMOTED);
        const std::string max = "max: 400ms";
        text.replace(text.find(max), max.size(), "max: 5s");
        return text;
    }));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    ASSERT_EQ(sim("listener gw silent"), "ok");
    ASSERT_EQ(sim("listener gw close"), "ok");
    ASSERT_TRUE(sim_says([](std::string_view out) {
        return first_requests(std::string(out)).size() >= CONNECTIONS + 1;
    })) << sim_out();
    // Connections 2 to 8 are the silent ones; 1 answered before.
    const std::vector<std::int64_t> firsts = first_requests(sim_out());
    EXPECT_GE(firsts[CONNECTIONS] - firsts[CONNECTIONS - 1], GROWN_NS)
        << sim_out();
    // The connection open now answers from here: its first valid answer
    // resets the back-off.
    ASSERT_EQ(sim("listener gw answer"), "ok");
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    const std::size_t answered = first_requests(sim_out()).size();
    ASSERT_EQ(sim("listener gw close"), "ok");
    ASSERT_TRUE(sim_says([answered](std::string_view out) {
        return first_requests(std::string(out)).size() > answered;
    }));
    const std::string out = sim_out();
    EXPECT_LE(first_requests(out).back() - last_close(out), RESET_WITHIN_NS)
        << out;
    EXPECT_TRUE(stops());
}

// --- Failure handling behind a gateway (tests 15, 19, 35; slice e-2a-2b) --

// A device that fails fast but whose first probe comes only 10 s after its
// demotion: nothing but polls reaches the unit in the meantime.
constexpr std::string_view FAILS_FAST_PROBES_LATE =
    "        timeout: 200ms\n"
    "        retries: 0\n"
    "        demote_after: 2\n"
    "        backoff: 10s\n";

// Test 15: devices that share a unit id share their failure count (3.4).
// d2 and d3 read unit 2: once it is silent, both are demoted after two
// time-outs between them, not two each. The time-outs the driver counted
// match the requests the simulator saw, all of them before the first probe
// (10 s later).
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::devices_sharing_a_unit_id() {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port, {device("d1", 1, FAILS_FAST, {point("p", "holding", 1)}),
                       device("d2", 2, FAILS_FAST_PROBES_LATE,
                              {point("p", "holding", 1)}),
                       device("d3", 2, FAILS_FAST_PROBES_LATE,
                              {point("q", "holding", 2)})});
        },
        "set gw 2 holding 2 8\n", {"d1.p", "d2.p", "d3.q"}));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(good("d3.q", 8));
    const std::size_t before = unit_requests(sim_out(), 2);
    ASSERT_EQ(sim("fault gw 2 silent"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d2.state", DEMOTED));
    EXPECT_TRUE(reaches("sys.dev.d3.state", DEMOTED));
    const std::size_t lost = unit_requests(sim_out(), 2) - before;
    EXPECT_EQ(lost, 2U) << sim_out();
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    // Stopped long before the first probe; the stop writes the counters
    // (D-389), which match every request the simulator saw.
    EXPECT_TRUE(stops());
    EXPECT_EQ(unit_requests(sim_out(), 2) - before, lost) << sim_out();
    EXPECT_EQ(as_int(read(handle("sys.dev.d2.timeouts"))) +
                  as_int(read(handle("sys.dev.d3.timeouts"))),
              static_cast<std::int64_t>(lost));
}

TEST_F(ModbusConformance, DevicesSharingAUnitIdShareTheirFailureCount) {
    devices_sharing_a_unit_id();
}

// d2's point `p` (holding 1) with `invalid_values: [0xFFFF]`.
std::string marked_point() {
    return "          - { name: p, poll_group: fast, invalid_values: "
           "[0xFFFF], address: { table: holding, register: 1, type: uint16 "
           "} }\n";
}

// Test 19: a sentinel-only answer never demotes. Once every value d2
// answers is its invalid marker, d2.p is BAD without COMM_FAIL, the
// sentinels are counted, and d2 stays RUNNING over many more answers than
// demote_after.
TEST_F(ModbusConformance, ASentinelOnlyAnswerNeverDemotes) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return tree(port,
                    {device("d1", 1, FAILS_FAST, {point("p", "holding", 1)}),
                     device("d2", 2, FAILS_FAST, {marked_point()})});
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("set gw 2 holding 1 0xFFFF"), "ok");
    EXPECT_TRUE(eventually(handle("d2.p"), [](const scada_value& value) {
        return value.quality == SCADA_QUALITY_BAD &&
               (value.quality_flags &
                (SCADA_FLAG_COMM_FAIL | SCADA_FLAG_NOT_INIT)) == 0;
    })) << driver_err();
    // Ten more answers of markers, as the simulator saw them (D-389).
    const std::size_t marked = unit_requests(sim_out(), 2);
    EXPECT_TRUE(sim_says([marked](std::string_view out) {
        return unit_requests(std::string(out), 2) >= marked + 10;
    })) << sim_out();
    EXPECT_EQ(as_int(read(handle("sys.dev.d2.state"))), RUNNING);
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d2.sentinels", 10));
    EXPECT_TRUE(finally_reaches("sys.dev.d2.timeouts", 0));
}

// Test 19: cached values with a health rule give COMM_FAIL (CS 4.9). A
// gateway answers d2's last values from its cache while its own status
// register (holding 5) says the device behind it is lost: d2.p is BAD with
// COMM_FAIL and keeps its value, and d2 is not demoted, since the gateway
// answers. Once the status says good again, d2.p reads GOOD.
TEST_F(ModbusConformance, CachedValuesWithAHealthRuleAreCommFail) {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            const std::string keys =
                std::string(FAILS_FAST) +
                "        health:\n"
                "          - { point: ok, good_when: 1, applies_to: [p], "
                "comm_fail: true }\n";
            return tree(
                port, {device("d1", 1, FAILS_FAST, {point("p", "holding", 1)}),
                       device("d2", 2, keys,
                              {point("p", "holding", 1),
                               point("ok", "holding", 5)})});
        },
        "set gw 2 holding 5 1\n", {"d1.p", "d2.p", "d2.ok"}));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    ASSERT_EQ(sim("set gw 2 holding 5 0"), "ok");
    EXPECT_TRUE(failed_keeping("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(good("d2.ok", 0));
    EXPECT_EQ(as_int(read(handle("sys.dev.d2.state"))), RUNNING);
    ASSERT_EQ(sim("set gw 2 holding 5 1"), "ok");
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(stops());
}

// Units 3 and up behind gw hold 100 + their unit id in holding 1.
constexpr std::int64_t GATEWAY_VALUES = 100;
// The dead unit of test 35.
constexpr int DEAD_UNIT = 3;

// The value unit `unit` behind gw holds in holding 1.
std::int64_t value_of(int unit) {
    if (unit == 1) {
        return SIM_VALUE;
    }
    if (unit == 2) {
        return UNIT_2_VALUE;
    }
    return GATEWAY_VALUES + unit;
}

std::string device_name(int unit) {
    return "d" + std::to_string(unit);
}

// The tree of units 1 to `units` behind gw, each device dK reading its
// holding register 1 as `p`, failing fast.
std::string gateway_of(std::uint16_t port, int units) {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp, host: 127.0.0.1, port: " +
        std::to_string(port) +
        ", reconnect: { min: 100ms, max: 400ms } }\n"
        "    devices:\n";
    for (int unit = 1; unit <= units; ++unit) {
        text += device(device_name(unit), unit, FAILS_FAST,
                       {point("p", "holding", 1)});
    }
    return text;
}

// The map lines of units 3 to `units` (units 1 and 2 are the fixture's).
std::string gateway_map(int units) {
    std::string lines;
    for (int unit = 3; unit <= units; ++unit) {
        lines += "device gw " + std::to_string(unit) + "\nset gw " +
                 std::to_string(unit) + " holding 1 " +
                 std::to_string(value_of(unit)) + "\n";
    }
    return lines;
}

std::vector<std::string> gateway_tags(int units) {
    std::vector<std::string> tags;
    for (int unit = 1; unit <= units; ++unit) {
        tags.push_back(device_name(unit) + ".p");
    }
    return tags;
}

// The poll period of the gateway's devices, and the window over which a
// live unit's polls are counted: 20 periods (D-281).
constexpr std::int64_t PERIOD_NS = 200'000'000;
constexpr std::int64_t WINDOW_NS = 20 * PERIOD_NS;

// The requests to `unit` in `out` from `from_ns` to `from_ns + WINDOW_NS`.
std::size_t polls_in_window(const std::string& out, int unit,
                            std::int64_t from_ns) {
    std::size_t polls = 0;
    for (const Request& request : requests_to(out, unit)) {
        if (request.time_ns >= from_ns &&
            request.time_ns < from_ns + WINDOW_NS) {
            ++polls;
        }
    }
    return polls;
}

// True when the requests in `out` reach `until_ns`.
bool requests_reach(std::string_view out, std::int64_t until_ns) {
    const std::vector<Request> requests = requests_in(std::string(out));
    return !requests.empty() && requests.back().time_ns >= until_ns;
}

// True when every unit of 1 to `units` but `dead` has at least two more
// requests in `out` than in `before`.
bool live_units_read_again(std::string_view out, const std::string& before,
                           int units, int dead) {
    const std::string now(out);
    for (int unit = 1; unit <= units; ++unit) {
        if (unit != dead &&
            unit_requests(now, unit) < unit_requests(before, unit) + 2) {
            return false;
        }
    }
    return true;
}

class ModbusGateway : public ModbusConformance,
                      public ::testing::WithParamInterface<int> {
protected:
    // Test 35's body, in every framing (#106, r-4).
    void one_dead_unit_demoted_alone();

    // The driver against units 1 to GetParam() behind gw.
    bool run_gateway() {
        const int units = GetParam();
        return run(
            [units](std::uint16_t port) { return gateway_of(port, units); },
            gateway_map(units), gateway_tags(units));
    }

    // Every unit but `dead` (0: none) reads GOOD with its value.
    ::testing::AssertionResult others_good(int dead) {
        for (int unit = 1; unit <= GetParam(); ++unit) {
            if (unit == dead) {
                continue;
            }
            if (const ::testing::AssertionResult one =
                    good(device_name(unit) + ".p", value_of(unit));
                !one) {
                return one;
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Over 20 periods from now, by the simulator's own times, each unit but
    // `dead` gets at least half its 20 polls. One of the two upper bounds of
    // the suites (D-281): a unit starved by the probes or by the dead unit's
    // time-outs gets far fewer.
    ::testing::AssertionResult live_units_keep_their_periods(int dead) {
        const std::vector<Request> now = requests_in(sim_out());
        if (now.empty()) {
            return ::testing::AssertionFailure() << "no request yet";
        }
        const std::int64_t from_ns = now.back().time_ns;
        if (!sim_says([from_ns](std::string_view out) {
                return requests_reach(out, from_ns + WINDOW_NS);
            })) {
            return ::testing::AssertionFailure() << "no window";
        }
        const std::string window = sim_out();
        constexpr auto LEAST =
            static_cast<std::size_t>(WINDOW_NS / PERIOD_NS / 2);
        for (int unit = 1; unit <= GetParam(); ++unit) {
            if (unit != dead &&
                polls_in_window(window, unit, from_ns) < LEAST) {
                return ::testing::AssertionFailure()
                       << "unit " << unit << ": "
                       << polls_in_window(window, unit, from_ns)
                       << " polls in the window";
            }
        }
        return ::testing::AssertionSuccess();
    }

    // Every unit but `dead` is RUNNING.
    ::testing::AssertionResult others_running(int dead) {
        for (int unit = 1; unit <= GetParam(); ++unit) {
            const std::string state = "sys.dev." + device_name(unit) + ".state";
            if (unit != dead && as_int(read(handle(state))) != RUNNING) {
                return ::testing::AssertionFailure() << state;
            }
        }
        return ::testing::AssertionSuccess();
    }
};

// Test 35: one dead unit behind a gateway of N. With unit 3 silent, d3 is
// demoted by its own count; every other unit stays GOOD and RUNNING and is
// read again after the demotion, and no connection is closed before the
// driver's own stop.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusGateway::one_dead_unit_demoted_alone() {
    ASSERT_TRUE(run_gateway());
    EXPECT_TRUE(others_good(0));
    ASSERT_EQ(sim("fault gw 3 silent"), "ok");
    EXPECT_TRUE(failed_keeping("d3.p", value_of(DEAD_UNIT)));
    EXPECT_TRUE(reaches("sys.dev.d3.state", DEMOTED));
    const std::string at_demotion = sim_out();
    EXPECT_TRUE(sim_says([&](std::string_view out) {
        return live_units_read_again(out, at_demotion, GetParam(), DEAD_UNIT);
    }));
    // Tests 12 and 35, "keep their periods" (D-281's rate bound).
    EXPECT_TRUE(live_units_keep_their_periods(DEAD_UNIT));
    EXPECT_TRUE(others_good(DEAD_UNIT));
    EXPECT_TRUE(others_running(DEAD_UNIT));
    EXPECT_EQ(count_of(sim_out(), "closed "), 0U) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

TEST_P(ModbusGateway, OneDeadUnitIsDemotedAloneWithNoReconnect) {
    one_dead_unit_demoted_alone();
}

// Test 35: a silent gateway. No unit answers: the time-outs soon cover
// every live unit and the connection is closed and made again.
TEST_P(ModbusGateway, ASilentGatewayIsReconnected) {
    ASSERT_TRUE(run_gateway());
    EXPECT_TRUE(others_good(0));
    ASSERT_EQ(sim("listener gw silent"), "ok");
    // The reconnect, as the simulator saw it (D-389).
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return accepts(out) >= 2;
    })) << sim_out();
    ASSERT_EQ(sim("listener gw answer"), "ok");
    EXPECT_TRUE(others_good(0));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.drv.c1.connects", 2));
}

INSTANTIATE_TEST_SUITE_P(OfFiveAndTwenty, ModbusGateway,
                         ::testing::Values(5, 20));

// --- Scheduling on the wire (DI 15 tests 10, 12 to 14) ---------------------

// The suite of the plan's and the scheduler's tests against the simulator:
// a CTest test of its own (slice e-2a-2).
class ModbusScheduling : public ModbusConformance {};

// True when `request`, a read of `table`'s function, covers any register of
// `first` to `last`.
bool covers(const Request& request, int first, int last) {
    return request.address <= last &&
           request.address + request.quantity - 1 >= first;
}

// The requests to `unit` in `out` that cover any of `first` to `last`.
std::vector<Request> covering(const std::string& out, int unit, int first,
                              int last) {
    std::vector<Request> found = requests_to(out, unit);
    std::erase_if(found, [first, last](const Request& request) {
        return !covers(request, first, last);
    });
    return found;
}

// Each request to `unit` in `out`, as "address+quantity", for a message.
std::string shapes(const std::string& out, int unit) {
    std::string text;
    for (const Request& request : requests_to(out, unit)) {
        text += std::to_string(request.address) + "+" +
                std::to_string(request.quantity) + " ";
    }
    return text;
}

// At least `least` requests to `unit` in `out`, every two at least
// `gap_ns` apart.
::testing::AssertionResult spaced_at_least(const std::string& out, int unit,
                                           std::size_t least,
                                           std::int64_t gap_ns) {
    const std::vector<Request> requests = requests_to(out, unit);
    if (requests.size() < least) {
        return ::testing::AssertionFailure()
               << requests.size() << " requests, under " << least;
    }
    for (std::size_t i = 1; i < requests.size(); ++i) {
        if (requests[i].time_ns - requests[i - 1].time_ns < gap_ns) {
            return ::testing::AssertionFailure()
                   << "requests " << i - 1 << " and " << i << " "
                   << requests[i].time_ns - requests[i - 1].time_ns
                   << " ns apart";
        }
    }
    return ::testing::AssertionSuccess();
}

// The requests to `unit` in `out` after its first poll and before its next,
// a poll of `period_ns` later: from 500 ms after the first request to 1 s
// before the next poll.
std::vector<Request> between_polls(const std::string& out, int unit,
                                   std::int64_t period_ns) {
    constexpr std::int64_t AFTER_POLL_NS = 500'000'000;
    constexpr std::int64_t BEFORE_NEXT_NS = 1'000'000'000;
    std::vector<Request> requests = requests_to(out, unit);
    if (requests.empty()) {
        return requests;
    }
    const std::int64_t first = requests.front().time_ns;
    std::erase_if(requests, [first, period_ns](const Request& request) {
        return request.time_ns <= first + AFTER_POLL_NS ||
               request.time_ns >= first + period_ns - BEFORE_NEXT_NS;
    });
    return requests;
}

// On the first connection of `unit` in `out`, the last request covers
// `first` to `last` (a lost read that was not tried again before the
// close), and the range is read again on a later connection.
::testing::AssertionResult lost_read_not_tried_again(const std::string& out,
                                                     int unit, int first,
                                                     int last) {
    std::vector<Request> requests = requests_to(out, unit);
    if (requests.empty()) {
        return ::testing::AssertionFailure() << "no request";
    }
    const int first_client = requests.front().client;
    const auto on_first = [first_client](const Request& request) {
        return request.client == first_client;
    };
    const auto last_on_first =
        std::find_if(requests.rbegin(), requests.rend(), on_first);
    if (!covers(*last_on_first, first, last)) {
        return ::testing::AssertionFailure()
               << "the first connection's last request is "
               << last_on_first->address << "+" << last_on_first->quantity;
    }
    std::erase_if(requests, on_first);
    if (std::ranges::none_of(requests, [first, last](const Request& request) {
            return covers(request, first, last);
        })) {
        return ::testing::AssertionFailure()
               << "the range was not read after the reconnect";
    }
    return ::testing::AssertionSuccess();
}

// Whether `unit` was read on a connection after its first one in `out`.
bool read_again_on_a_later_connection(const std::string& out, int unit) {
    const std::vector<Request> requests = requests_to(out, unit);
    return !requests.empty() &&
           std::ranges::any_of(requests, [&requests](const Request& request) {
               return request.client != requests.front().client;
           });
}

// Whether `out` has at least three reads of `unit` covering `address`,
// all on one connection: one before a broken answer, the broken one, and
// one after, with no reconnect between.
bool read_again_on_its_connection(const std::string& out, int unit,
                                  int address) {
    std::vector<Request> requests = requests_to(out, unit);
    std::erase_if(requests, [address](const Request& request) {
        return !covers(request, address, address);
    });
    constexpr std::size_t BEFORE_BROKEN_AFTER = 3;
    return requests.size() >= BEFORE_BROKEN_AFTER &&
           std::ranges::all_of(requests, [&requests](const Request& request) {
               return request.client == requests.front().client;
           });
}

// In `out`, a read of `unit` covering `address` that was not answered
// (the next line about the line is another request), and the next read
// covering it at least one 200 ms poll period later: the lost read was not
// tried again at once, and was read again at the next poll.
bool lost_read_read_at_the_next_poll(const std::string& out, int unit,
                                     int address) {
    constexpr std::int64_t POLL_NS = 200'000'000;
    constexpr std::int64_t NEXT_POLL_NS = POLL_NS - 20'000'000;
    const std::vector<Request> requests = requests_to(out, unit);
    for (std::size_t i = 0; i + 1 < requests.size(); ++i) {
        if (!covers(requests[i], address, address)) {
            continue;
        }
        const std::string line =
            "request " + std::to_string(requests[i].time_ns);
        const std::size_t here = out.find(line);
        const std::size_t next_line = out.find('\n', here);
        if (here == std::string::npos || next_line == std::string::npos ||
            out.compare(next_line + 1, std::string_view("request").size(),
                        "request") != 0) {
            continue;  // answered
        }
        for (std::size_t j = i + 1; j < requests.size(); ++j) {
            if (covers(requests[j], address, address)) {
                return requests[j].time_ns - requests[i].time_ns >=
                       NEXT_POLL_NS;
            }
        }
        return false;
    }
    return false;
}

// Test 10: eight adjacent holding registers of one poll group are one
// request on the wire, at every poll: the simulator sees only reads of
// address 1, quantity 8.
TEST_F(ModbusScheduling, AdjacentRegistersAreOneRequestOnTheWire) {
    constexpr int UNIT = 3;
    constexpr int FIRST = 1;
    constexpr int COUNT = 8;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device(
                    "d3", UNIT, "",
                    {point("r1", "holding", 1), point("r2", "holding", 2),
                     point("r3", "holding", 3), point("r4", "holding", 4),
                     point("r5", "holding", 5), point("r6", "holding", 6),
                     point("r7", "holding", 7), point("r8", "holding", 8)})});
        },
        "device gw 3\nset gw 3 holding 1 1 2 3 4 5 6 7 8\n",
        {"d3.r1", "d3.r2", "d3.r3", "d3.r4", "d3.r5", "d3.r6", "d3.r7",
         "d3.r8"}));
    EXPECT_TRUE(good("d3.r8", COUNT));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= 5;
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d3.requests", 5));
    const std::vector<Request> requests = requests_to(sim_out(), UNIT);
    EXPECT_GE(requests.size(), 5U);
    EXPECT_TRUE(std::ranges::all_of(requests, [](const Request& request) {
        return request.function == 3 && request.address == FIRST &&
               request.quantity == COUNT;
    })) << shapes(sim_out(), UNIT);
}

// Test 10, the ranges: the device answers zeros for unmapped registers and
// the plan may bridge a gap of 4, but holding 3 and 4 are `no_read` and are
// never read, inside a block or alone; holding 10 and 11 are `exclusive`
// and are read alone, never merged with 9 or 12 beside them.
TEST_F(ModbusScheduling, NoReadAndExclusiveRangesAreHonouredOnTheWire) {
    constexpr int UNIT = 4;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d4", UNIT,
                        "        read: { max_gap: 4, gap_policy: reads_zero, "
                        "ranges: [ { kind: no_read, table: holding, first: 3, "
                        "last: 4 }, { kind: exclusive, table: holding, "
                        "first: 10, last: 11 } ] }\n",
                        {point("a1", "holding", 1), point("a2", "holding", 2),
                         point("a5", "holding", 5), point("a6", "holding", 6),
                         point("b9", "holding", 9), point("b10", "holding", 10),
                         point("b11", "holding", 11),
                         point("b12", "holding", 12)})});
        },
        "device gw 4 gap zero\nset gw 4 holding 1 1 2\nset gw 4 holding 5 5 6\n"
        "set gw 4 holding 9 9 10 11 12\n",
        {"d4.a1", "d4.a2", "d4.a5", "d4.a6", "d4.b9", "d4.b10", "d4.b11",
         "d4.b12"}));
    EXPECT_TRUE(good("d4.a6", 6));
    EXPECT_TRUE(good("d4.b10", 10));
    EXPECT_TRUE(good("d4.b12", 12));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= 8;
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d4.requests", 8));
    const std::string out = sim_out();
    EXPECT_TRUE(covering(out, UNIT, 3, 4).empty()) << shapes(out, UNIT);
    const std::vector<Request> exclusive = covering(out, UNIT, 10, 11);
    EXPECT_FALSE(exclusive.empty());
    EXPECT_TRUE(std::ranges::all_of(exclusive, [](const Request& request) {
        return request.address == 10 && request.quantity == 2;
    })) << shapes(out, UNIT);
}

// Test 12: a device's `min_request_interval` of 300 ms keeps every two of
// its requests at least that far apart, though its two tables make two
// requests per 200 ms poll. The times are the simulator's, taken when a
// request's last byte was read, so a gap differs from the driver's by the
// two requests' delivery delays; 10 ms is allowed for that (299.7 ms seen
// for a 300 ms interval). Pacing that failed would show gaps near 0 or the
// poll's 200 ms.
void ModbusConformance::
    no_two_requests_to_a_device_are_closer_than_its_interval() {
    constexpr int UNIT = 3;
    constexpr std::int64_t INTERVAL_NS = 300'000'000;
    constexpr std::int64_t DELIVERY_JITTER_NS = 10'000'000;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d3", UNIT, "        min_request_interval: 300ms\n",
                        {point("h", "holding", 1), point("i", "input", 1)})});
        },
        "device gw 3\nset gw 3 holding 1 4\nset gw 3 input 1 5\n",
        {"d3.h", "d3.i"}));
    EXPECT_TRUE(good("d3.i", 5));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= 8;
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d3.requests", 8));
    EXPECT_TRUE(
        spaced_at_least(sim_out(), UNIT, 8, INTERVAL_NS - DELIVERY_JITTER_NS));
}

TEST_F(ModbusScheduling, NoTwoRequestsToADeviceAreCloserThanItsInterval) {
    no_two_requests_to_a_device_are_closer_than_its_interval();
}

// Test 13: an idle device gets a keep-alive outside every side-effect
// range. Its points are polled every 10 s; with `keepalive: 1s` requests
// come between the polls, and none of those reads holding 1, the device's
// `side_effect` range.
TEST_F(ModbusScheduling, AnIdleDeviceGetsAKeepAliveOutsideItsSideEffectRange) {
    constexpr int UNIT = 3;
    constexpr std::int64_t SLOW_PERIOD_NS = 10'000'000'000;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port, {device("d3", UNIT,
                              "        keepalive: 1s\n"
                              "        read: { ranges: [ { kind: side_effect, "
                              "table: holding, first: 1, last: 1 } ] }\n",
                              {point("s", "holding", 1, "slow"),
                               point("q", "holding", 5, "slow")})});
        },
        "device gw 3\nset gw 3 holding 1 4\nset gw 3 holding 5 6\n",
        {"d3.s", "d3.q"}));
    EXPECT_TRUE(good("d3.q", 6));
    // The first poll, then at least two keep-alives before the next poll.
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return between_polls(std::string(out), UNIT, SLOW_PERIOD_NS).size() >=
               2;
    }));
    EXPECT_TRUE(stops());
    const std::vector<Request> between =
        between_polls(sim_out(), UNIT, SLOW_PERIOD_NS);
    EXPECT_GE(between.size(), 2U);
    EXPECT_TRUE(std::ranges::none_of(between, [](const Request& request) {
        return covers(request, 1, 1);
    })) << shapes(sim_out(), UNIT);
}

// Test 14: a read of a `side_effect` range whose answer is lost is never
// read again on its connection. On `tcp` and, since D-322, on
// `rtu_over_tcp` the time-out closes the connection at once (7.3), and the
// next read of the range comes on a new one; d4, another unit behind the
// same gateway, sees the reconnect and keeps its value and RUNNING in every
// change stored meanwhile (row 36). On `rtu` nothing closes: the range is
// read at the next poll on the same port.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::lost_side_effect_read_not_retried() {
    constexpr int UNIT = 3;
    constexpr int OTHER = 4;
    constexpr std::int64_t OTHER_VALUE = 9;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d3", UNIT,
                        std::string(FAILS_FAST) +
                            "        read: { ranges: [ { kind: "
                            "side_effect, table: holding, first: 1, "
                            "last: 1 } ] }\n",
                        {point("s", "holding", 1), point("q", "holding", 2)}),
                 device("d4", OTHER, "", {point("v", "holding", 1)})});
        },
        "device gw 3\nset gw 3 holding 1 4 7\nrange gw 3 side_effect holding 1 "
        "1\ndevice gw 4\nset gw 4 holding 1 9\n",
        {"d3.s", "d3.q", "d4.v"}));
    EXPECT_TRUE(good("d3.q", 7));
    EXPECT_TRUE(good("d4.v", OTHER_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d4.state", RUNNING));
    drain();
    ASSERT_EQ(sim("fault gw 3 silent addresses 1 1 times 1"), "ok");
    if (channel_type() == "rtu") {
        // On a line a read time-out closes nothing (7.2, 7.3): the lost
        // read is never tried again (6.6), and the range is read at the
        // next poll on the same port.
        EXPECT_TRUE(sim_says([](std::string_view out) {
            return lost_read_read_at_the_next_poll(std::string(out), UNIT, 1);
        })) << shapes(sim_out(), UNIT);
        EXPECT_TRUE(good("d3.q", 7));
        EXPECT_TRUE(stops());
        EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
        // The flags may be lost: logged once, with the device and the
        // range's table and first address (7.3; D-322).
        EXPECT_EQ(count_of(driver_err(),
                           R"(MESSAGE_ID="driver-side-effect-lost" )"
                           R"(CHANNEL="c1" DEVICE="d3" TABLE="holding" )"
                           R"(FIRST="1" )"),
                  1U)
            << driver_err();
        return;
    }
    // The lost read closed the connection; a second one reads again (the
    // simulator's log shows it; `connects` is checked after the stop).
    EXPECT_TRUE(good("d3.q", 7));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return lost_read_not_tried_again(std::string(out), UNIT, 1, 1);
    })) << shapes(sim_out(), UNIT);
    // d4 read again on the new connection, its value and state kept
    // throughout (row 36).
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return read_again_on_a_later_connection(std::string(out), OTHER);
    })) << shapes(sim_out(), OTHER);
    EXPECT_TRUE(good("d4.v", OTHER_VALUE));
    const std::vector<scada_change> changes = changes_since_drain();
    EXPECT_FALSE(left(changes, "d4.v", OTHER_VALUE));
    EXPECT_FALSE(left(changes, "sys.dev.d4.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.drv.c1.connects", 2));
    // Closed, and logged as lost: the request may have reached the device,
    // which then cleared its flags (D-322, round 1).
    EXPECT_EQ(
        count_of(driver_err(), R"(MESSAGE_ID="driver-side-effect-lost" )"
                               R"(CHANNEL="c1" DEVICE="d3" TABLE="holding" )"
                               R"(FIRST="1" )"),
        1U)
        << driver_err();
}

// Test 14, a broken answer (D-322, round 1): the device answered, so its
// flags are cleared; the loss is logged once on every framing, and the
// read is not tried again. Only `tcp` closes, as for any broken frame on
// it (7.3); `rtu_over_tcp` and `rtu` read the range again on the same
// connection or port.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::broken_side_effect_answer_is_lost() {
    constexpr int UNIT = 3;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d3", UNIT,
                        std::string(FAILS_FAST) +
                            "        read: { ranges: [ { kind: "
                            "side_effect, table: holding, first: 1, "
                            "last: 1 } ] }\n",
                        {point("s", "holding", 1), point("q", "holding", 2)})});
        },
        "device gw 3\nset gw 3 holding 1 4 7\nrange gw 3 side_effect holding 1 "
        "1\n",
        {"d3.s", "d3.q"}));
    EXPECT_TRUE(good("d3.q", 7));
    ASSERT_EQ(sim("fault gw 3 broken addresses 1 1 times 1"), "ok");
    if (channel_type() == "tcp") {
        EXPECT_TRUE(sim_says([](std::string_view out) {
            return read_again_on_a_later_connection(std::string(out), UNIT);
        })) << shapes(sim_out(), UNIT);
    } else {
        EXPECT_TRUE(sim_says([](std::string_view out) {
            return read_again_on_its_connection(std::string(out), UNIT, 1);
        })) << shapes(sim_out(), UNIT);
    }
    EXPECT_TRUE(good("d3.q", 7));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(
        finally_counts("sys.drv.c1.connects", channel_type() == "tcp" ? 2 : 1));
    EXPECT_EQ(
        count_of(driver_err(), R"(MESSAGE_ID="driver-side-effect-lost" )"
                               R"(CHANNEL="c1" DEVICE="d3" TABLE="holding" )"
                               R"(FIRST="1" )"),
        1U)
        << driver_err();
}

// Test 14, DI 0.78 (D-386): a gateway's 0x0B (target failed to respond)
// to the side-effect read is logged once as lost: the unit may have read
// and cleared its flags. The connection is kept (R-19), and d3.q, read by
// another request, stays GOOD.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a test body moved out of TEST_F; the count is GoogleTest's assertion macros, not checked in a TEST_F (D-288)
void ModbusConformance::a_silent_target_loses_a_side_effect_read() {
    constexpr int UNIT = 3;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device("d3", UNIT,
                        std::string(FAILS_FAST) +
                            "        read: { ranges: [ { kind: "
                            "side_effect, table: holding, first: 1, "
                            "last: 1 } ] }\n",
                        {point("s", "holding", 1), point("q", "holding", 2)})});
        },
        "device gw 3\nset gw 3 holding 1 4 7\nrange gw 3 side_effect holding 1 "
        "1\n",
        {"d3.s", "d3.q"}));
    EXPECT_TRUE(good("d3.q", 7));
    ASSERT_EQ(sim("fault gw 3 exception 11 addresses 1 1 times 1"), "ok");
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-side-effect-lost" )"
                            R"(CHANNEL="c1" DEVICE="d3" TABLE="holding" )"
                            R"(FIRST="1" )"))
        << driver_err();
    EXPECT_TRUE(good("d3.q", 7));
    EXPECT_TRUE(reaches("sys.drv.c1.connects", 1));
    EXPECT_TRUE(stops());
    EXPECT_EQ(
        count_of(driver_err(), R"(MESSAGE_ID="driver-side-effect-lost" )"), 1U)
        << driver_err();
}

TEST_F(ModbusScheduling, ALostSideEffectReadIsNeverReadAgainOnItsConnection) {
    lost_side_effect_read_not_retried();
}

TEST_F(ModbusScheduling, ABrokenSideEffectAnswerIsLoggedAsLost) {
    broken_side_effect_answer_is_lost();
}

TEST_F(ModbusScheduling, ASilentTargetLosesASideEffectRead) {
    a_silent_target_loses_a_side_effect_read();
}

// --- Reads on the wire (tests 10, 14, 20, 39; slice e-2a-2b-2) ------------

// Test 10: an `atomic` range is never split. d4 reads holding 4 to 7 with at
// most two registers per request; without the range the plan would read
// 4-5 and 6-7, splitting 5-6, which the simulator refuses (exception 03).
// Every request that reads 5 or 6 reads both, and every point is GOOD.
TEST_F(ModbusScheduling, AnAtomicRangeIsNeverSplitOnTheWire) {
    constexpr int UNIT = 4;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device(
                    "d4", UNIT,
                    "        max_values_per_request: 2\n"
                    "        read: { ranges: [ { kind: atomic, table: "
                    "holding, first: 5, last: 6 } ] }\n",
                    {point("a4", "holding", 4), point("a5", "holding", 5),
                     point("a6", "holding", 6), point("a7", "holding", 7)})});
        },
        "device gw 4\nset gw 4 holding 4 4 5 6 7\n"
        "range gw 4 atomic holding 5 6\n",
        {"d4.a4", "d4.a5", "d4.a6", "d4.a7"}));
    EXPECT_TRUE(
        all_good({{"d4.a4", 4}, {"d4.a5", 5}, {"d4.a6", 6}, {"d4.a7", 7}}));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= 9;
    })) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d4.requests", 9));
    const std::string out = sim_out();
    const std::vector<Request> atomic = covering(out, UNIT, 5, 6);
    EXPECT_FALSE(atomic.empty());
    EXPECT_TRUE(std::ranges::all_of(atomic, [](const Request& request) {
        return request.address <= 5 &&
               request.address + request.quantity - 1 >= 6;
    })) << shapes(out, UNIT);
}

// Every two of `requests` at least `gap_ns` apart.
::testing::AssertionResult each_apart(const std::vector<Request>& requests,
                                      std::int64_t gap_ns) {
    for (std::size_t i = 1; i < requests.size(); ++i) {
        if (requests[i].time_ns - requests[i - 1].time_ns < gap_ns) {
            return ::testing::AssertionFailure()
                   << "reads " << i - 1 << " and " << i << " "
                   << requests[i].time_ns - requests[i - 1].time_ns
                   << " ns apart";
        }
    }
    return ::testing::AssertionSuccess();
}

// No request to `unit` in `out` from the `from`th to the `until`th, both
// included, reads `address`.
::testing::AssertionResult probes_skip(const std::string& out, int unit,
                                       std::size_t from, std::size_t until,
                                       int address) {
    const std::vector<Request> requests = requests_to(out, unit);
    for (std::size_t index = from; index <= until && index < requests.size();
         ++index) {
        if (covers(requests[index], address, address)) {
            return ::testing::AssertionFailure()
                   << "request " << index << " reads " << address << "\n"
                   << shapes(out, unit);
        }
    }
    return ::testing::AssertionSuccess();
}

// Test 14: a `side_effect` range is read once per poll, and never by a
// probe or the check that follows the recovery. d5's range is holding 20,
// polled every 200 ms with holding 1: no two reads of it are closer than
// half the period. A second read in one poll would be a few ms after the
// first; a read delivered late shortens the next gap by its delay, which
// under load reached 15.5 ms (D-281). While d5 is demoted, its probes (at
// least two, 1 s apart) never read it, nor does the first request after
// the fault is cleared.
TEST_F(ModbusScheduling, ASideEffectRangeIsReadOncePerPollAndNeverByAProbe) {
    constexpr int UNIT = 5;
    constexpr std::int64_t HALF_A_POLL_NS = 100'000'000;
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(port,
                        {device("d5", UNIT,
                                std::string(FAILS_FAST) +
                                    "        read: { ranges: [ { kind: "
                                    "side_effect, table: holding, first: 20, "
                                    "last: 20 } ] }\n",
                                {point("p", "holding", 1),
                                 point("se", "holding", 20)})});
        },
        "device gw 5\nset gw 5 holding 1 51\nset gw 5 holding 20 520\n"
        "range gw 5 side_effect holding 20 20\n",
        {"d5.p", "d5.se"}));
    EXPECT_TRUE(good("d5.p", 51));
    EXPECT_TRUE(sim_says([](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= 10;
    })) << sim_out();
    const std::vector<Request> polls = covering(sim_out(), UNIT, 20, 20);
    ASSERT_GE(polls.size(), 3U);
    EXPECT_TRUE(each_apart(polls, HALF_A_POLL_NS)) << shapes(sim_out(), UNIT);
    ASSERT_EQ(sim("fault gw 5 silent"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d5.state", DEMOTED));
    const std::size_t demoted_at = unit_requests(sim_out(), UNIT);
    EXPECT_TRUE(sim_says([demoted_at](std::string_view out) {
        return unit_requests(std::string(out), UNIT) >= demoted_at + 2;
    }));
    const std::size_t cleared_at = unit_requests(sim_out(), UNIT);
    ASSERT_EQ(sim("clear gw 5"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d5.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d5.requests", 10));
    EXPECT_TRUE(probes_skip(sim_out(), UNIT, demoted_at, cleared_at, 20));
}

// Test 20: a restart detected from a configured indication. d1's uptime
// (holding 7) goes back from 100 to its first value, 5, after the
// simulator's `restart` of unit 1: the restart is counted and logged, and
// d1 reads again, RUNNING. The new identity check and the end of the
// selections are the engine's tests (#104).
TEST_F(ModbusConformance, AnUptimeThatGoesBackIsARestart) {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(
                port,
                {device(
                    "d1", 1,
                    std::string(FAILS_FAST) + "        restart_indication:\n"
                                              "          - { point: up, rule: "
                                              "decreases }\n",
                    {point("p", "holding", 1), point("up", "holding", 7)})});
        },
        "set gw 1 holding 7 5\n", {"d1.p", "d1.up"}));
    EXPECT_TRUE(good("d1.up", 5));
    ASSERT_EQ(sim("set gw 1 holding 7 100"), "ok");
    EXPECT_TRUE(good("d1.up", 100));
    ASSERT_EQ(sim("restart gw 1 300"), "ok");
    EXPECT_TRUE(good("d1.up", 5));
    EXPECT_TRUE(reaches("sys.dev.d1.state", RUNNING));
    EXPECT_TRUE(good("d1.p", SIM_VALUE));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.restarts", 1));
    EXPECT_GE(restart_counts(driver_err()), 1U) << driver_err();
}

// Test 39's tree: d1 (unit 1) with `level` (holding 2) and `se` (holding
// 20, a side_effect range), each the target of an output; probed only
// after 60 s, so that within the test's waits only a READ_NOW probes it;
// d2 (unit 2) polled all along.
std::string read_now_tree(std::uint16_t port) {
    return tree(port,
                {device("d1", 1,
                        "        timeout: 200ms\n"
                        "        retries: 0\n"
                        "        demote_after: 2\n"
                        "        backoff: 60s\n"
                        "        read: { ranges: [ { kind: side_effect, "
                        "table: holding, first: 20, last: 20 } ] }\n",
                        {point("p", "holding", 1),
                         "          - { name: level, access: rw, storage: "
                         "volatile, poll_group: fast, address: { table: "
                         "holding, register: 2, type: uint16 } }\n",
                         "          - { name: se, access: rw, storage: "
                         "volatile, poll_group: fast, address: { table: "
                         "holding, register: 20, type: uint16 } }\n"}),
                 device("d2", 2, FAILS_FAST, {point("p", "holding", 1)})}) +
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true }\n"
           "  - { name: out2, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.se, no_feedback: true }\n";
}

// The reason of a result is its protocol_error's upper 16 bits (DI 9.4).
constexpr int REASON_SHIFT = 16;

// The result of `result` is `status` with the reason `reason` (0: none).
::testing::AssertionResult ended(
    const std::optional<scada_write_result>& result, std::uint8_t status,
    std::int32_t reason) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != status ||
        (reason != 0 && result->protocol_error >> REASON_SHIFT != reason)) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// Test 39 and test 14's READ_NOW: on a demoted device, a READ_NOW is a
// probe: unanswered, it times out; a second within 10 s is refused BUSY.
// After 10 s (by the simulator's clock, which d2's polls move on), a
// READ_NOW of the device that answers again recovers it, long before its
// 60 s back-off. A READ_NOW of a point in a side_effect range is refused
// NOT_SUPPORTED, nothing sent.
TEST_F(ModbusConformance, AReadNowProbesADemotedDeviceOnceIn10Seconds) {
    constexpr std::int32_t BUSY = 19;
    constexpr std::int32_t NOT_SUPPORTED_REASON = 24;
    constexpr std::int64_t TEN_S_NS = 10'000'000'000;
    with_requester({.sources = {"cmd"},
                    .tags = {{"out1.mode", "int64"}, {"out2.mode", "int64"}}});
    use_sources({"cmd"});
    ASSERT_TRUE(run(read_now_tree, "set gw 1 holding 2 12\n",
                    {"d1.p", "d1.level", "d1.se", "d2.p"}));
    std::unique_ptr<Requester> requester =
        Requester::attach(base().string(), {"cmd"}, "modbus");
    ASSERT_NE(requester, nullptr);
    const std::uint32_t level = requester->handle("d1.level");
    EXPECT_TRUE(good("d1.level", 12));
    ASSERT_EQ(sim("fault gw 1 silent"), "ok");
    EXPECT_TRUE(reaches("sys.dev.d1.state", DEMOTED));
    EXPECT_TRUE(ended(
        post_and_answer(*requester, request_of(level, SCADA_OP_READ_NOW, 0)),
        SCADA_RESULT_TIMEOUT, 0));
    const std::int64_t probed_ns = requests_to(sim_out(), 1).back().time_ns;
    EXPECT_TRUE(ended(
        post_and_answer(*requester, request_of(level, SCADA_OP_READ_NOW, 0)),
        SCADA_RESULT_REJECTED, BUSY));
    ASSERT_EQ(sim("clear gw 1"), "ok");
    ASSERT_TRUE(sim_says([probed_ns](std::string_view out) {
        return requests_reach(out, probed_ns + TEN_S_NS);
    }));
    EXPECT_TRUE(ended(
        post_and_answer(*requester, request_of(level, SCADA_OP_READ_NOW, 0)),
        SCADA_RESULT_OK, 0));
    EXPECT_TRUE(reaches("sys.dev.d1.state", RUNNING));
    EXPECT_TRUE(
        ended(post_and_answer(*requester, request_of(requester->handle("d1.se"),
                                                     SCADA_OP_READ_NOW, 0)),
              SCADA_RESULT_REJECTED, NOT_SUPPORTED_REASON));
    EXPECT_TRUE(stops());
}

// --- rtu_over_tcp (#106, slice r-3b) ---------------------------------------

// The connections the simulator saw closed, by either side.
std::size_t closes(const std::string& out) {
    std::istringstream lines(out);
    std::string line;
    std::size_t count = 0;
    while (std::getline(lines, line)) {
        if (line.starts_with("closed ")) {
            ++count;
        }
    }
    return count;
}

// The keys of a device that fails slowly enough to count its requests: a
// 200 ms time-out, one retry, demoted after 2 failures and probed only
// after 30 s.
constexpr std::string_view RETRIES_ONCE =
    "        timeout: 200ms\n"
    "        retries: 1\n"
    "        demote_after: 2\n"
    "        backoff: 30s\n";

// d1 (unit 1) and d2 (unit 2) behind an RTU-over-TCP gateway, or on a
// serial line with `type` `rtu`, each with the keys `keys`.
std::string two_units_over_rtu(std::uint16_t port, std::string_view keys,
                               std::string_view type = "rtu_over_tcp") {
    return tree(port,
                {device("d1", 1, keys, {point("p", "holding", 1)}),
                 device("d2", 2, keys, {point("p", "holding", 1)})},
                type);
}

class ModbusRtuOverTcp : public ModbusConformance {
protected:
    ModbusRtuOverTcp() { use_rtu_over_tcp(); }

    // After the control command `fault` on unit 2's answers, d2 is
    // retried within `retries` and demoted COMM_FAIL: at least 4 requests
    // to unit 2 from the fault to its demotion (2 failures of 1 + 1
    // retry), the probe being 30 s away. d1 stays GOOD, and the one
    // connection is never closed.
    ::testing::AssertionResult retried_then_comm_fail(
        const std::string& fault) {
        const std::size_t before = unit_requests(sim_out(), 2);
        if (const std::string reply = sim(fault); reply != "ok") {
            return ::testing::AssertionFailure() << fault << ": " << reply;
        }
        ::testing::AssertionResult step = reaches("sys.dev.d2.state", DEMOTED);
        const std::size_t sent = unit_requests(sim_out(), 2) - before;
        if (step) {
            step = failed_keeping("d2.p", UNIT_2_VALUE);
        }
        if (step) {
            step = good("d1.p", SIM_VALUE);
        }
        if (step && sent < 4U) {
            step = ::testing::AssertionFailure()
                   << sent << " requests to unit 2 before its demotion";
        }
        if (step && closes(sim_out()) != 0U) {
            step = ::testing::AssertionFailure() << "a connection closed";
        }
        // One connection throughout: the caller checks `connects` after the
        // stop, which writes it at once (D-389).
        return step ? step : step << sim_out();
    }
};

// Both units read GOOD through the gateway, in RTU framing on one TCP
// connection: the simulator's listener parses nothing else.
TEST_F(ModbusRtuOverTcp, TwoUnitsReadThroughTheGatewayInRtuFraming) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    EXPECT_EQ(closes(sim_out()), 0U) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// Acceptance item 2 (DI 7.1, annex A "Timeout, broken frame"): an answer
// with a wrong CRC is a broken answer. It is retried within `retries`,
// then the request fails: COMM_FAIL, counted toward demotion. Unlike on
// `tcp`, the connection stays open: RTU frames have a boundary to return
// to.
TEST_F(ModbusRtuOverTcp, ABadCrcIsRetriedThenCommFailWithoutAClose) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 broken"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// The same for a noise byte before the answer: the frame that follows is
// no answer of unit 2's.
TEST_F(ModbusRtuOverTcp, ANoiseByteIsRetriedThenCommFailWithoutAClose) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 noise 1"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// The round trip of each read function (#106, r-3b): the driver's RTU
// request, the simulator's parse and answer, the driver's decode, for
// functions 1 to 4.
TEST_F(ModbusRtuOverTcp, EachReadFunctionReadsItsTable) {
    reads_each_table();
}

// A noise byte of unit 2's own id: the line reads unit 2 with a wrong
// function (annex A, "wrong function" for the request's unit), a broken
// answer, retried and then COMM_FAIL in the same way. The rest of the line
// fails its CRC as well, so which check broke it is the unit test's
// (RtuFrameState.AnotherFunctionFromTheUnitIsBrokenAtItsSecondByte).
TEST_F(ModbusRtuOverTcp, TheRequestedUnitWithAWrongFunctionIsABrokenAnswer) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 noise 1 2"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// A time-out is the same: retried, then COMM_FAIL and demoted.
TEST_F(ModbusRtuOverTcp, ATimeOutIsRetriedThenCommFailWithoutAClose) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 silent"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// Test 42, the read time-out (DI 7.3): with the whole gateway silent, both
// units time out far past the run that closes a `tcp` connection (3), yet
// the connection is kept. Once the gateway answers again both read GOOD on
// it.
TEST_F(ModbusRtuOverTcp, ReadTimeOutsNeverCloseTheConnection) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    const std::size_t before =
        unit_requests(sim_out(), 1) + unit_requests(sim_out(), 2);
    ASSERT_EQ(sim("listener gw silent"), "ok");
    EXPECT_TRUE(failed_keeping("d1.p", SIM_VALUE));
    EXPECT_TRUE(failed_keeping("d2.p", UNIT_2_VALUE));
    // Six unanswered requests, twice the default `lost_after_timeouts`.
    EXPECT_TRUE(sim_says([before](std::string_view out) {
        const std::string text(out);
        return unit_requests(text, 1) + unit_requests(text, 2) >= before + 6;
    })) << sim_out();
    ASSERT_EQ(sim("listener gw answer"), "ok");
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    EXPECT_EQ(closes(sim_out()), 0U) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// Test 42, another unit's answer (DI 7.3): every answer to unit 1 names
// unit 2. It is dropped, not taken for d1's and not a broken answer: d1
// times out and goes COMM_FAIL. It counts against no unit: d2 stays
// RUNNING and GOOD with no error and no time-out, and the connection is
// kept.
TEST_F(ModbusRtuOverTcp, AnAnswerOfAnotherUnitIsDroppedAndCountsAgainstNone) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_over_rtu(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    ASSERT_EQ(sim("fault gw 1 other_unit"), "ok");
    EXPECT_TRUE(failed_keeping("d1.p", SIM_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d1.state", DEMOTED));
    // The WARNING of 11.3 (DI 0.26, D-288): d1's, the unit it waited for
    // and the one the frame carried.
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-stale-frame" CHANNEL="c1" )"
                            R"(DEVICE="d1" EXPECTED_UNIT="1" )"
                            R"(RECEIVED_UNIT="2" COUNT=")"));
    // d2's counts once the drops have happened: after the record, and after
    // d1's demotion, its second time-out, which waited through d2's turns;
    // read as the stop wrote them (D-389).
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d2.state", RUNNING));
    EXPECT_EQ(closes(sim_out()), 0U) << sim_out();
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.timeouts", 2));
    EXPECT_TRUE(finally_reaches("sys.dev.d2.errors", 0));
    EXPECT_TRUE(finally_reaches("sys.dev.d2.timeouts", 0));
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// --- rtu on a serial line (#106, slice r-3c) ------------------------------
// The simulator serves the line on a pseudo-terminal, which the driver
// opens as its serial port (SerialTransport): the same checks as through a
// gateway, where the line has no connection to close.

// A `request` or `answer` line of the simulator, in the order written: its
// time (ns, CLOCK_MONOTONIC), the unit of a request, the bytes of an answer.
struct LineEvent {
    bool answer = false;
    std::int64_t time_ns = 0;
    int unit = 0;
    int bytes = 0;
};

std::vector<LineEvent> line_events(const std::string& out) {
    std::vector<LineEvent> found;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string name;
        int client = 0;
        LineEvent event;
        if (!(words >> kind >> event.time_ns >> name >> client)) {
            continue;
        }
        if (kind == "request" && words >> event.unit) {
            found.push_back(event);
        } else if (kind == "answer" && words >> event.bytes) {
            event.answer = true;
            found.push_back(event);
        }
    }
    return found;
}

// The silences from an answer to the request that follows it directly.
// The answer's time is taken before its first byte is written and the
// request's after its first byte is read, so each is at least the silence
// the driver kept from the last byte it received: a lower bound that load
// can only lengthen (D-288).
std::vector<std::int64_t> silences_after_answers(
    const std::vector<LineEvent>& events) {
    std::vector<std::int64_t> silences;
    for (std::size_t i = 1; i < events.size(); ++i) {
        if (events[i - 1].answer && !events[i].answer) {
            silences.push_back(events[i].time_ns - events[i - 1].time_ns);
        }
    }
    return silences;
}

class ModbusRtu : public ModbusRtuOverTcp {
protected:
    ModbusRtu() { use_rtu(); }

    // A silence of the simulator's lines that `found` finds in them, once
    // it does; -1 if none is found within the wait.
    std::int64_t silence_once(const std::function<std::optional<std::int64_t>(
                                  const std::vector<LineEvent>&)>& found) {
        if (!sim_says([&found](std::string_view out) {
                return found(line_events(std::string(out))).has_value();
            })) {
            return -1;
        }
        return found(line_events(sim_out())).value_or(-1);
    }
};

// d1 and d2 on the line, with `keys`.
std::string two_units_on_the_line(std::uint16_t port, std::string_view keys) {
    return two_units_over_rtu(port, keys, "rtu");
}

// Both units read GOOD on one line, opened once.
TEST_F(ModbusRtu, TwoUnitsReadOnTheLine) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// Functions 1 to 4 on the line: the driver's request, the simulator's
// parse and answer, the driver's decode.
TEST_F(ModbusRtu, EachReadFunctionReadsItsTable) {
    reads_each_table();
}

// Acceptance item 2 on the line: a wrong CRC is a broken answer, retried
// within `retries`, then COMM_FAIL and counted toward demotion; the port
// stays open.
TEST_F(ModbusRtu, ABadCrcIsRetriedThenCommFail) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 broken"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// A noise byte before the answer: the same.
TEST_F(ModbusRtu, ANoiseByteIsRetriedThenCommFail) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 noise 1"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// A time-out: the same.
TEST_F(ModbusRtu, ATimeOutIsRetriedThenCommFail) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, RETRIES_ONCE);
    }));
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(retried_then_comm_fail("fault gw 2 silent"));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// DI 11.3, 0.27: the open of the port logs its RS-485 settings, which a
// pty does not have: RS485 "not supported", with the errno's text.
TEST_F(ModbusRtu, AnOpenOfThePortLogsItsRs485Settings) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    EXPECT_TRUE(driver_logs(
        R"(MESSAGE_ID="driver-serial-rs485" CHANNEL="c1" PORT=")" +
        pty_path(1) +
        R"(" RS485="not supported" )"
        R"(ERRNO="ENOTTY: inappropriate ioctl for device" COUNT="1")"));
    EXPECT_TRUE(stops());
}

// Another unit's answer on the line: every answer to unit 1 names unit 2.
// It is dropped and logged (DI 0.26), d1 times out and is demoted, and d2
// stays RUNNING and GOOD with no error and no time-out.
TEST_F(ModbusRtu, AnAnswerOfAnotherUnitIsDroppedAndCountsAgainstNone) {
    ASSERT_TRUE(run([](std::uint16_t port) {
        return two_units_on_the_line(port, FAILS_FAST);
    }));
    EXPECT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d2.p", UNIT_2_VALUE}}));
    ASSERT_EQ(sim("fault gw 1 other_unit"), "ok");
    EXPECT_TRUE(failed_keeping("d1.p", SIM_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d1.state", DEMOTED));
    EXPECT_TRUE(driver_logs(R"(MESSAGE_ID="driver-stale-frame" CHANNEL="c1" )"
                            R"(DEVICE="d1" EXPECTED_UNIT="1" )"
                            R"(RECEIVED_UNIT="2" COUNT=")"));
    // d2's counts once the drops have happened, as the stop wrote them.
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(reaches("sys.dev.d2.state", RUNNING));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.timeouts", 2));
    EXPECT_TRUE(finally_reaches("sys.dev.d2.errors", 0));
    EXPECT_TRUE(finally_reaches("sys.dev.d2.timeouts", 0));
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
}

// --- The conformance tests in every framing (#106, r-4) --------------------
//
// The tests whose outcome depends on what crosses the wire: exception
// answers, silence, unit ids on a shared line, a gateway's answers, the
// connection or port. Each is the body of the `tcp` test of the same name
// (ModbusConformance, ModbusScheduling, ModbusGateway), run on the fixture's
// framing; the tests above the frame are cited in the index, not run again.

// Over `rtu_over_tcp` and on a line.
TEST_F(ModbusRtuOverTcp, AnIllegalAddressSplitsAMergedReadOnce) {
    an_illegal_address_splits_a_merged_read_once();
}

TEST_F(ModbusRtuOverTcp, IllegalFunctionAndIllegalValueAreAbsent) {
    illegal_function_and_illegal_value_are_absent();
}

TEST_F(ModbusRtuOverTcp, AServerFailureIsInvalidWithoutCommFail) {
    a_server_failure_is_invalid_without_comm_fail();
}

TEST_F(ModbusRtuOverTcp, AFullPeriodOfServerFailuresIsRefusing) {
    a_full_period_of_server_failures_is_refusing();
}

TEST_F(ModbusRtuOverTcp, AnotherExceptionCodeIsInvalidAndCounted) {
    another_exception_code_is_invalid_and_counted();
}

TEST_F(ModbusRtuOverTcp, ABusyAnswerNeverDemotes) {
    a_busy_answer_never_demotes();
}

TEST_F(ModbusRtuOverTcp, ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers) {
    silent_unit_demoted_probed_recovers();
}

TEST_F(ModbusRtuOverTcp, DevicesSharingAUnitIdShareTheirFailureCount) {
    devices_sharing_a_unit_id();
}

TEST_F(ModbusRtuOverTcp, ALostSideEffectReadIsNeverReadAgainOnItsConnection) {
    lost_side_effect_read_not_retried();
}

TEST_F(ModbusRtuOverTcp, ABrokenSideEffectAnswerIsLoggedAsLost) {
    broken_side_effect_answer_is_lost();
}

TEST_F(ModbusRtuOverTcp, ASilentTargetLosesASideEffectRead) {
    a_silent_target_loses_a_side_effect_read();
}

TEST_F(ModbusRtu, AnIllegalAddressSplitsAMergedReadOnce) {
    an_illegal_address_splits_a_merged_read_once();
}

TEST_F(ModbusRtu, IllegalFunctionAndIllegalValueAreAbsent) {
    illegal_function_and_illegal_value_are_absent();
}

TEST_F(ModbusRtu, AServerFailureIsInvalidWithoutCommFail) {
    a_server_failure_is_invalid_without_comm_fail();
}

TEST_F(ModbusRtu, AFullPeriodOfServerFailuresIsRefusing) {
    a_full_period_of_server_failures_is_refusing();
}

TEST_F(ModbusRtu, AnotherExceptionCodeIsInvalidAndCounted) {
    another_exception_code_is_invalid_and_counted();
}

TEST_F(ModbusRtu, ABusyAnswerNeverDemotes) {
    a_busy_answer_never_demotes();
}

TEST_F(ModbusRtu, ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers) {
    silent_unit_demoted_probed_recovers();
}

TEST_F(ModbusRtu, DevicesSharingAUnitIdShareTheirFailureCount) {
    devices_sharing_a_unit_id();
}

TEST_F(ModbusRtu, ALostSideEffectReadIsNeverReadAgainOnItsConnection) {
    lost_side_effect_read_not_retried();
}

TEST_F(ModbusRtu, ABrokenSideEffectAnswerIsLoggedAsLost) {
    broken_side_effect_answer_is_lost();
}

// Over `rtu_over_tcp` only: a gateway's route, and the connection to it,
// have no counterpart on a line (a port that vanishes is
// ModbusRtuPortVanish's). TheReconnectBackOffResetsOnlyAfterAnAnswer is
// `tcp`'s alone: its connections are lost to the run of read time-outs,
// which never closes an `rtu_over_tcp` connection (7.3).
TEST_F(ModbusRtuOverTcp, AGatewayWithoutARouteDemotesThatUnitOnly) {
    a_gateway_without_a_route_demotes_that_unit_only();
}

TEST_F(ModbusRtuOverTcp,
       ALostConnectionFailsEveryDeviceAndARefusedOneIsConnecting) {
    lost_and_refused_connection();
}

// On a line: a device's request interval with the line's gap besides.
TEST_F(ModbusRtu, NoTwoRequestsToADeviceAreCloserThanItsInterval) {
    no_two_requests_to_a_device_are_closer_than_its_interval();
}

// Test 35 in either framing: one dead unit of 5 and of 20, through a
// gateway and on one line.
class ModbusRtuOverTcpGateway : public ModbusGateway {
protected:
    ModbusRtuOverTcpGateway() { use_rtu_over_tcp(); }
};

TEST_P(ModbusRtuOverTcpGateway, OneDeadUnitIsDemotedAloneWithNoReconnect) {
    one_dead_unit_demoted_alone();
}

INSTANTIATE_TEST_SUITE_P(OfFiveAndTwenty, ModbusRtuOverTcpGateway,
                         ::testing::Values(5, 20));

class ModbusRtuGateway : public ModbusGateway {
protected:
    ModbusRtuGateway() { use_rtu(); }
};

TEST_P(ModbusRtuGateway, OneDeadUnitIsDemotedAloneWithNoReconnect) {
    one_dead_unit_demoted_alone();
}

INSTANTIATE_TEST_SUITE_P(OfFiveAndTwenty, ModbusRtuGateway,
                         ::testing::Values(5, 20));

// --- The line's timing (#106, slice r-3d) ----------------------------------

// A line's format and the least silences the driver must keep on it,
// written out here from DI 7.1 and 7.2, apart from timing.h, rounded down:
// the inter-frame gap (3.5 characters, at least 1.75 ms above 19,200
// bit/s, plus `turnaround`) and the quiet time after a time-out or a
// broken answer (the 3.5 characters with a floor of 20 ms, and never less
// than the gap).
struct LineCase {
    const char* name;
    std::uint32_t baud;
    int stop_bits;
    int turnaround_ms;
    std::int64_t gap_ns;
    std::int64_t quiet_ns;
};

// How GoogleTest prints a LineCase in a failure: by its name, with its
// bounds, rather than as bytes.
std::ostream& operator<<(std::ostream& out, const LineCase& line) {
    return out << line.name << " (gap " << line.gap_ns << " ns, quiet "
               << line.quiet_ns << " ns)";
}

// Acceptance item 3: 1,200, 9,600, 19,200 and 115,200 bit/s, each in 8N1
// (10 bits a character) and 8N2 (11), and 9,600 8N1 with a turnaround of
// 50 ms.
constexpr std::array<LineCase, 9> LINE_CASES{{
    {"At1200In8N1", 1'200, 1, 0, 29'166'666, 29'166'666},
    {"At1200In8N2", 1'200, 2, 0, 32'083'333, 32'083'333},
    {"At9600In8N1", 9'600, 1, 0, 3'645'833, 20'000'000},
    {"At9600In8N2", 9'600, 2, 0, 4'010'416, 20'000'000},
    {"At19200In8N1", 19'200, 1, 0, 1'822'916, 20'000'000},
    {"At19200In8N2", 19'200, 2, 0, 2'005'208, 20'000'000},
    {"At115200In8N1", 115'200, 1, 0, 1'750'000, 20'000'000},
    {"At115200In8N2", 115'200, 2, 0, 1'750'000, 20'000'000},
    {"At9600In8N1WithATurnaroundOf50Ms", 9'600, 1, 50, 53'645'833, 53'645'833},
}};

// The time `bytes` characters take on the line of `line`, rounded down.
std::int64_t chars_ns(const LineCase& line, std::int64_t bytes) {
    constexpr std::int64_t NS_PER_SECOND = 1'000'000'000;
    const std::int64_t bits = 1 + 8 + line.stop_bits;
    return bytes * bits * NS_PER_SECOND / line.baud;
}

// Fails fast enough for a fault to show, and never demotes in these tests.
constexpr std::string_view ON_THE_LINE =
    "        timeout: 200ms\n"
    "        retries: 0\n"
    "        demote_after: 3\n"
    "        backoff: 1s\n";
constexpr std::int64_t ON_THE_LINE_TIMEOUT_NS = 200'000'000;

// The holding register of q, and what the simulator holds there.
constexpr int Q_REGISTER = 200;
constexpr std::int64_t Q_VALUE = 77;
// The simulator's map line of q's value.
std::string q_map() {
    return "set gw 1 holding " + std::to_string(Q_REGISTER) + " " +
           std::to_string(Q_VALUE) + "\n";
}

// d1 with p (holding 1) and q (holding 200), which are read apart (125
// registers at most a read), and d2 with p, all in the 200 ms group: three
// requests a cycle, each after an answer, so that the silence the driver
// keeps decides when each is sent.
std::string three_reads_on_the_line(std::uint16_t port) {
    return tree(
        port,
        {device("d1", 1, ON_THE_LINE,
                {point("p", "holding", 1), point("q", "holding", Q_REGISTER)}),
         device("d2", 2, ON_THE_LINE, {point("p", "holding", 1)})},
        "rtu");
}

// The shortest silence after an answer in `seen`, once there are at least
// 30 of them.
std::optional<std::int64_t> least_of_30_silences(
    const std::vector<LineEvent>& seen) {
    constexpr std::size_t SILENCES = 30;
    const std::vector<std::int64_t> silences = silences_after_answers(seen);
    if (silences.size() < SILENCES) {
        return std::nullopt;
    }
    return *std::min_element(silences.begin(), silences.end());
}

// The silence after the answer with a noise byte (8 bytes: unit, function,
// count, 2 data bytes, CRC and the noise) to the request after it.
std::optional<std::int64_t> silence_after_the_noisy_answer(
    const std::vector<LineEvent>& seen) {
    constexpr int NOISY_BYTES = 8;
    for (std::size_t i = 0; i + 1 < seen.size(); ++i) {
        if (seen[i].answer && seen[i].bytes == NOISY_BYTES &&
            !seen[i + 1].answer) {
            return seen[i + 1].time_ns - seen[i].time_ns;
        }
    }
    return std::nullopt;
}

// The silence from the answer before an unanswered request to the request
// after it.
std::optional<std::int64_t> silence_around_the_unanswered(
    const std::vector<LineEvent>& seen) {
    for (std::size_t i = 1; i + 1 < seen.size(); ++i) {
        if (!seen[i].answer && !seen[i + 1].answer && seen[i - 1].answer) {
            return seen[i + 1].time_ns - seen[i - 1].time_ns;
        }
    }
    return std::nullopt;
}

class ModbusRtuLine : public ModbusRtu,
                      public ::testing::WithParamInterface<LineCase> {
protected:
    // The driver on the line of GetParam() with three_reads_on_the_line(),
    // every point read GOOD.
    bool run_on_the_line() {
        const LineCase& line = GetParam();
        std::string keys =
            "baud: " + std::to_string(line.baud) +
            ", parity: none, stop_bits: " + std::to_string(line.stop_bits);
        if (line.turnaround_ms != 0) {
            keys +=
                ", turnaround: " + std::to_string(line.turnaround_ms) + "ms";
        }
        use_rtu(keys);
        return run(three_reads_on_the_line, q_map(),
                   {"d1.p", "d1.q", "d2.p"}) &&
               all_good({{"d1.p", SIM_VALUE},
                         {"d1.q", Q_VALUE},
                         {"d2.p", UNIT_2_VALUE}});
    }
};

// Acceptance item 3 (DI 7.2): at every rate and format, each request that
// follows an answer comes at least the inter-frame gap after it, over 30
// such silences.
TEST_P(ModbusRtuLine, EachRequestKeepsTheGapAfterTheAnswerBeforeIt) {
    ASSERT_TRUE(run_on_the_line());
    EXPECT_GE(silence_once(least_of_30_silences), GetParam().gap_ns)
        << sim_out();
    EXPECT_TRUE(stops());
}

// After a broken answer (DI 7.2): a noise byte before d2's answer, which
// the simulator reports as one byte longer. The next request on the line,
// to any unit, comes at least the quiet time after it.
TEST_P(ModbusRtuLine, ABrokenAnswerIsFollowedByTheQuietTime) {
    ASSERT_TRUE(run_on_the_line());
    ASSERT_EQ(sim("fault gw 2 noise 1 times 1"), "ok");
    EXPECT_GE(silence_once(silence_after_the_noisy_answer), GetParam().quiet_ns)
        << sim_out();
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(stops());
}

// After a time-out (DI 7.1, 7.2): d2 does not answer once. Its request
// came at least the gap after the answer before it; it times out the
// request's 8 characters on the line plus `timeout` after it was sent, and
// the next request on the line comes at least the quiet time after that.
TEST_P(ModbusRtuLine, ATimeOutIsFollowedByTheQuietTime) {
    ASSERT_TRUE(run_on_the_line());
    const LineCase& line = GetParam();
    ASSERT_EQ(sim("fault gw 2 silent times 1"), "ok");
    constexpr std::int64_t REQUEST_BYTES = 8;
    EXPECT_GE(silence_once(silence_around_the_unanswered),
              line.gap_ns + chars_ns(line, REQUEST_BYTES) +
                  ON_THE_LINE_TIMEOUT_NS + line.quiet_ns)
        << sim_out();
    EXPECT_TRUE(good("d2.p", UNIT_2_VALUE));
    EXPECT_TRUE(stops());
}

INSTANTIATE_TEST_SUITE_P(Rates, ModbusRtuLine, ::testing::ValuesIn(LINE_CASES),
                         [](const ::testing::TestParamInfo<LineCase>& line) {
                             return std::string(line.param.name);
                         });

// The line of ModbusRtuLateAnswer: 115,200 bit/s 8N1 and a turnaround of
// 500 ms, so that the quiet time after a time-out lasts 501.75 ms and an
// answer 350 ms late falls well inside it, whatever the load.
constexpr std::string_view LATE_LINE =
    "baud: 115200, parity: none, stop_bits: 1, turnaround: 500ms";

// In `seen`, an answer at least 300 ms after the request just before it,
// followed by a request and then 5 more requests: the silence from the
// late answer to the next request, once all that is there.
std::optional<std::int64_t> silence_after_a_late_answer_and_6_requests(
    const std::vector<LineEvent>& seen) {
    constexpr std::int64_t LATE_NS = 300'000'000;
    constexpr std::ptrdiff_t AFTER = 6;
    for (std::size_t i = 1; i + 1 < seen.size(); ++i) {
        if (!seen[i].answer || seen[i - 1].answer ||
            seen[i].time_ns - seen[i - 1].time_ns < LATE_NS) {
            continue;
        }
        const auto later = seen.begin() + static_cast<std::ptrdiff_t>(i) + 1;
        if (later->answer ||
            std::count_if(later, seen.end(), [](const LineEvent& event) {
                return !event.answer;
            }) < AFTER) {
            return std::nullopt;
        }
        return later->time_ns - seen[i].time_ns;
    }
    return std::nullopt;
}

// `point(...)` with `max_age` 3 s: the 500 ms turnaround reads each of
// d1's two points about once a second, and up to 1.7 s apart around the
// time-out, longer than the default of 600 ms (3 periods).
std::string point_aged_3s(std::string_view name, int reg) {
    std::string text = point(name, "holding", reg);
    const std::size_t end = text.rfind(" }");
    text.insert(end, ", max_age: 3s");
    return text;
}

class ModbusRtuLateAnswer : public ModbusRtu {
protected:
    ModbusRtuLateAnswer() { use_rtu(std::string(LATE_LINE)); }

    // Follows every change of d1.p and d1.q, as the driver wrote them,
    // until `found` finds its silence in the simulator's lines: none may
    // take the other point's value, which is what reading the late answer
    // to p's request as the answer to q's next request (or the reverse)
    // would write. Fails when `found` does not find it within the wait.
    ::testing::AssertionResult no_value_crossed_until(
        const std::function<std::optional<std::int64_t>(
            const std::vector<LineEvent>&)>& found) {
        const std::uint32_t point_p = handle("d1.p");
        const std::uint32_t point_q = handle("d1.q");
        std::size_t changes = 0;
        const auto end = SteadyClock::now() + WAIT_LIMIT;
        while (!found(line_events(sim_out())).has_value()) {
            if (SteadyClock::now() >= end) {
                return ::testing::AssertionFailure()
                       << "no late answer and 6 requests after it: "
                       << sim_out();
            }
            const std::optional<scada_change> change =
                next_change(std::chrono::milliseconds(50));
            if (!change.has_value()) {
                continue;
            }
            ++changes;
            const auto value = std::bit_cast<std::int64_t>(change->value);
            if ((change->handle == point_q && value == SIM_VALUE) ||
                (change->handle == point_p && value == Q_VALUE)) {
                return ::testing::AssertionFailure()
                       << (change->handle == point_q ? "d1.q" : "d1.p")
                       << " took the other point's value " << value << " after "
                       << changes << " changes";
            }
        }
        return ::testing::AssertionSuccess() << changes << " changes";
    }
};

// A late answer after a time-out on the line (DI 7.2): d1.p's request is
// answered 350 ms late, after its 200 ms time-out, while the line keeps
// its quiet time, so the answer comes before the next request: what the
// test is about. The answer is discarded, not read as the answer of the
// next request of the same shape (d1.q's or d1.p's own): over the whole
// window, from before the fault to six requests after the late answer,
// neither point ever takes the other's value, and both end GOOD (not
// STALE) with their own, on the same port. No frame was stale: d1.q's own
// answer never came unasked. The discard is the only defence here, as a
// late answer of the same unit and shape cannot be told from the next
// request's own (DI 7.2, "what remains"), so taking it would write no
// stale frame either: the change log is the proof. The delayed request
// itself ends as a time-out: d1 counts at least 1, where an answer taken
// as that request's own, late, counts none, which only this count shows.
// At least 1, not exactly 1: that also assumed that no other request
// timed out in about 6 s of polling, which a stall of the simulator over
// the 200 ms time-out breaks (D-325).
TEST_F(ModbusRtuLateAnswer, ALateAnswerAfterATimeOutIsDiscarded) {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            return tree(port,
                        {device("d1", 1, ON_THE_LINE,
                                {point_aged_3s("p", 1),
                                 point_aged_3s("q", Q_REGISTER)})},
                        "rtu");
        },
        q_map(), {"d1.p", "d1.q"}));
    ASSERT_TRUE(all_good({{"d1.p", SIM_VALUE}, {"d1.q", Q_VALUE}}));
    drain();
    ASSERT_EQ(sim("fault gw 1 delay 350 addresses 1 1 times 1"), "ok");
    EXPECT_TRUE(
        no_value_crossed_until(silence_after_a_late_answer_and_6_requests));
    EXPECT_TRUE(good_with(read(handle("d1.p")), SIM_VALUE))
        << as_int(read(handle("d1.p")));
    EXPECT_TRUE(good_with(read(handle("d1.q")), Q_VALUE))
        << as_int(read(handle("d1.q")));
    EXPECT_TRUE(stops());
    EXPECT_TRUE(finally_counts("sys.dev.d1.timeouts", 1)) << "\n" << sim_out();
    EXPECT_TRUE(finally_reaches("sys.drv.c1.connects", 1));
    EXPECT_EQ(count_of(driver_err(), R"(MESSAGE_ID="driver-stale-frame")"), 0U)
        << driver_err();
}

// The block-read merging factor of phase 2's acceptance (reference 18.2;
// issue #108, slice 108-c; D-340), on the wire: two devices of one shape,
// MERGE_POINTS single-register points MERGE_SPACING registers apart, the
// device answering zeros for unmapped registers (`gap_policy:
// reads_zero`), the largest request MERGE_MAX_REGISTERS registers; one
// with `max_gap: 0`, one with `max_gap: 1`. Each poll reads exactly the
// planner's blocks (`merged_requests`, the planner's documented rule, DI
// 6.3), every request one of them and nothing outside them; the plan's
// count is published as `requests_per_scan`; every point reads its own
// register and none a bridged one (CS A.4: bridged registers are never
// decoded). PlanMerging.* checks the same rule over a grid.
class ModbusMergingBase : public ModbusConformance {};

// CLOCK_MONOTONIC now, in ns: the clock of a tag's `update_mono_ns`.
std::int64_t monotonic_ns() {
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    constexpr std::int64_t NS_PER_S = 1'000'000'000;
    return (static_cast<std::int64_t>(now.tv_sec) * NS_PER_S) + now.tv_nsec;
}

// 126 points: the planner's rule gives 2 requests with `max_gap: 1`,
// ceil(126 / floor((125 + 1) / 2)), where ceil((2N - 1) / 125) would give
// 3 (the committee's ruling on PR c).
constexpr int MERGE_POINTS = 126;
constexpr int MERGE_SPACING = 2;
constexpr int MERGE_MAX_REGISTERS = 125;
// The first point's register; the points sit at the odd registers 1 to
// 251, the gaps at the even ones between.
constexpr int MERGE_FIRST = 1;
// What the simulator holds: a point's register its address plus
// POINT_BASE, a bridged register its address plus GAP_BASE, a value no
// point holds.
constexpr int POINT_BASE = 1000;
constexpr int GAP_BASE = 30000;
// The poll cycles watched: each reads every block once.
constexpr std::int64_t MERGE_CYCLES = 10;
// The two devices: unit, name, `max_gap`.
struct Merged {
    int unit = 0;
    std::string name;
    int max_gap = 0;
};
const std::array<Merged, 2>& merged_devices() {
    static const std::array<Merged, 2> DEVICES{
        Merged{.unit = 3, .name = "m0", .max_gap = 0},
        Merged{.unit = 4, .name = "m1", .max_gap = 1}};
    return DEVICES;
}

int merge_register(int point) {
    return MERGE_FIRST + (point * MERGE_SPACING);
}

std::string merge_point_name(const Merged& device, int point) {
    return device.name + ".r" + std::to_string(point);
}

// The device text of `device`, its MERGE_POINTS points in the fast group.
std::string merged_device_text(const Merged& device) {
    std::string text = "      - name: " + device.name +
                       "\n        unit_id: " + std::to_string(device.unit) +
                       "\n        read: { max_registers: " +
                       std::to_string(MERGE_MAX_REGISTERS) +
                       ", max_gap: " + std::to_string(device.max_gap) +
                       ", gap_policy: reads_zero }\n        points:\n";
    for (int index = 0; index < MERGE_POINTS; ++index) {
        text += point("r" + std::to_string(index), "holding",
                      merge_register(index));
    }
    return text;
}

// The simulator's map: both units, every register from the first point's
// to the last's set, the points' and the gaps' apart.
std::string merged_map() {
    std::string map;
    for (const Merged& device : merged_devices()) {
        const std::string unit = std::to_string(device.unit);
        map += "device gw ";
        map += unit;
        map += " gap zero\nset gw ";
        map += unit;
        map += " holding ";
        map += std::to_string(MERGE_FIRST);
        for (int reg = MERGE_FIRST; reg <= merge_register(MERGE_POINTS - 1);
             ++reg) {
            const bool is_point = (reg - MERGE_FIRST) % MERGE_SPACING == 0;
            map +=
                " " + std::to_string(reg + (is_point ? POINT_BASE : GAP_BASE));
        }
        map += "\n";
    }
    return map;
}

// The blocks the planner makes for `device`, by its rule: in address
// order, each as long as MERGE_MAX_REGISTERS allows, bridging a gap only
// within `max_gap`. Each as (first register, quantity).
std::vector<std::pair<int, int>> expected_blocks(const Merged& device) {
    std::vector<std::pair<int, int>> blocks;
    const bool bridges = MERGE_SPACING - 1 <= device.max_gap;
    int first = merge_register(0);
    int last = first;
    for (int point = 1; point < MERGE_POINTS; ++point) {
        const int reg = merge_register(point);
        if (bridges && reg - first + 1 <= MERGE_MAX_REGISTERS) {
            last = reg;
            continue;
        }
        blocks.emplace_back(first, last - first + 1);
        first = reg;
        last = reg;
    }
    blocks.emplace_back(first, last - first + 1);
    return blocks;
}

// Every request to `device` is one of its blocks, each block is read as
// often as every other (within the one cycle the window may cut), and at
// least MERGE_CYCLES times.
::testing::AssertionResult reads_exactly_its_blocks(const std::string& out,
                                                    const Merged& device) {
    const std::vector<std::pair<int, int>> blocks = expected_blocks(device);
    std::map<std::pair<int, int>, std::int64_t> seen;
    for (const Request& request : requests_to(out, device.unit)) {
        const std::pair<int, int> shape{request.address, request.quantity};
        if (request.function != 3 ||
            std::find(blocks.begin(), blocks.end(), shape) == blocks.end()) {
            return ::testing::AssertionFailure()
                   << device.name << ": a request of " << request.quantity
                   << " at " << request.address << ", function "
                   << request.function << ", which is no block of the plan";
        }
        ++seen[shape];
    }
    std::int64_t least = std::numeric_limits<std::int64_t>::max();
    std::int64_t most = 0;
    for (const auto& block : blocks) {
        least = std::min(least, seen[block]);
        most = std::max(most, seen[block]);
    }
    if (least < MERGE_CYCLES || most - least > 1) {
        return ::testing::AssertionFailure()
               << device.name << ": each of the " << blocks.size()
               << " blocks read " << least << " to " << most << " times";
    }
    return ::testing::AssertionSuccess();
}

// The point tags of both devices.
std::vector<std::string> merged_tags() {
    std::vector<std::string> tags;
    for (const Merged& device : merged_devices()) {
        for (int point = 0; point < MERGE_POINTS; ++point) {
            tags.push_back(merge_point_name(device, point));
        }
    }
    return tags;
}

// The requests of one poll of `device` by the planner's rule.
std::int64_t planned_requests(const Merged& device) {
    return static_cast<std::int64_t>(scada::test::merged_requests(
        MERGE_POINTS, MERGE_SPACING, MERGE_MAX_REGISTERS,
        static_cast<std::uint64_t>(device.max_gap)));
}

class ModbusMerging : public ModbusMergingBase {
protected:
    // The change count of each point of `device`, in point order.
    std::vector<std::uint32_t> change_counts(const Merged& device) {
        std::vector<std::uint32_t> changes;
        changes.reserve(static_cast<std::size_t>(MERGE_POINTS));
        for (int point = 0; point < MERGE_POINTS; ++point) {
            changes.push_back(
                read(handle(merge_point_name(device, point))).change_count);
        }
        return changes;
    }

    // Point `point` of `device` written after `started` with its change
    // count still `changes`.
    ::testing::AssertionResult written_unchanged(const Merged& device,
                                                 int point,
                                                 std::int64_t started,
                                                 std::uint32_t changes) {
        const std::string name = merge_point_name(device, point);
        const scada_value value = read(handle(name));
        if (value.update_mono_ns <= started) {
            return ::testing::AssertionFailure()
                   << name << " not written since " << started;
        }
        if (value.change_count != changes) {
            return ::testing::AssertionFailure()
                   << name << " changed: " << changes << " to "
                   << value.change_count;
        }
        return ::testing::AssertionSuccess();
    }

    // Every point of `device` its own register's value, so no bridged
    // register is decoded or published; `requests_per_scan` the rule's
    // count; at least MERGE_CYCLES + 1 polls made.
    void check_device(const Merged& device) {
        SCOPED_TRACE(device.name);
        const std::int64_t planned = planned_requests(device);
        ASSERT_EQ(static_cast<std::int64_t>(expected_blocks(device).size()),
                  planned);
        for (int point = 0; point < MERGE_POINTS; ++point) {
            EXPECT_TRUE(good(merge_point_name(device, point),
                             merge_register(point) + POINT_BASE));
        }
        EXPECT_TRUE(
            reaches("sys.dev." + device.name + ".requests_per_scan", planned));
        // The polls as the simulator saw them; `requests` is checked after
        // the stop, which writes it at once (D-389).
        const auto made =
            static_cast<std::size_t>(planned * (MERGE_CYCLES + 1));
        EXPECT_TRUE(sim_says([&device, made](std::string_view out) {
            return unit_requests(std::string(out), device.unit) >= made;
        })) << sim_out();
    }

    // After the stop: `device`'s counters as the stop wrote them (D-389):
    // every poll counted, no invalid and no sentinel sample.
    void check_counted(const Merged& device) {
        SCOPED_TRACE(device.name);
        const std::string prefix = "sys.dev." + device.name;
        EXPECT_TRUE(
            finally_counts(prefix + ".requests",
                           planned_requests(device) * (MERGE_CYCLES + 1)));
        EXPECT_TRUE(finally_reaches(prefix + ".invalid", 0));
        EXPECT_TRUE(finally_reaches(prefix + ".sentinels", 0));
    }

    // Every point of `device` delivered at every poll (SCADA's review of
    // PR 562): from a window's start, at least WINDOW_POLLS polls later,
    // each point was written within the window (its update time is later
    // than the window's start) and kept its value (its change count is
    // unchanged); the device counted no invalid and no sentinel sample.
    void check_delivered(const Merged& device) {
        SCOPED_TRACE(device.name);
        constexpr std::int64_t WINDOW_POLLS = 2;
        const std::vector<std::uint32_t> changes = change_counts(device);
        const std::int64_t started = monotonic_ns();
        // WINDOW_POLLS polls answered: the simulator has seen the requests
        // of one poll more (D-389: `requests` is written every 10 s).
        const std::size_t sent = unit_requests(sim_out(), device.unit);
        const auto window = static_cast<std::size_t>(planned_requests(device) *
                                                     (WINDOW_POLLS + 1));
        ASSERT_TRUE(sim_says([&device, sent, window](std::string_view out) {
            return unit_requests(std::string(out), device.unit) >=
                   sent + window;
        })) << sim_out();
        for (int point = 0; point < MERGE_POINTS; ++point) {
            EXPECT_TRUE(
                written_unchanged(device, point, started,
                                  changes[static_cast<std::size_t>(point)]));
        }
        EXPECT_EQ(as_int(read(handle("sys.dev." + device.name + ".invalid"))),
                  0);
        EXPECT_EQ(as_int(read(handle("sys.dev." + device.name + ".sentinels"))),
                  0);
    }
};

TEST_F(ModbusMerging, EachPollReadsThePlannersBlocksAndNothingElse) {
    ASSERT_TRUE(run(
        [](std::uint16_t port) {
            const auto& devices = merged_devices();
            return tree(port, {merged_device_text(devices[0]),
                               merged_device_text(devices[1])});
        },
        merged_map(), merged_tags()));
    for (const Merged& device : merged_devices()) {
        check_device(device);
    }
    for (const Merged& device : merged_devices()) {
        check_delivered(device);
    }
    EXPECT_TRUE(stops());
    const std::string out = sim_out();
    for (const Merged& device : merged_devices()) {
        EXPECT_TRUE(reads_exactly_its_blocks(out, device))
            << shapes(out, device.unit);
        check_counted(device);
    }
    const auto& devices = merged_devices();
    std::cout << "merging: " << MERGE_POINTS << " points " << MERGE_SPACING
              << " apart, max_registers " << MERGE_MAX_REGISTERS
              << ": max_gap 0 " << planned_requests(devices[0])
              << " requests a poll, max_gap 1 " << planned_requests(devices[1])
              << ", factor "
              << static_cast<double>(planned_requests(devices[0])) /
                     static_cast<double>(planned_requests(devices[1]))
              << "\n";
}

}  // namespace
}  // namespace scada::test::driver_it
