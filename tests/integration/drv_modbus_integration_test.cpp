// The Modbus driver process (issue #105, slice e-1; decision D-257):
// scada-drv-modbus --store against scada-tagd and scada-modbus-sim, with a
// store written as scada-conf writes it. A `tcp` channel runs; an
// `rtu_over_tcp` channel is bound but not run until #106 (D-244).

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "requester.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/drv_modbus/protocol.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view CONFIG_ID =
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
constexpr std::uint64_t CONFIG_ID_TAG = 0xCCCC'CCCC'CCCC'CCCCU;
// The `config_id` of a second version, and its first 64 bits.
constexpr std::string_view CONFIG_ID_2 =
    "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
constexpr std::uint64_t CONFIG_ID_2_TAG = 0xDDDD'DDDD'DDDD'DDDDU;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
// `config_state` APPLIED (DI 11.1).
constexpr std::uint64_t APPLIED = 1;
// What the simulator holds at unit 1, holding register 1.
constexpr std::int64_t SIM_VALUE = 42;
// An output's mode MANUAL, and the reason NOT_SUPPORTED of a result (DI
// 9.4: the reason in the upper 16 bits).
constexpr std::int64_t MANUAL = 2;
constexpr std::int32_t NOT_SUPPORTED = 24 << 16;

std::string hex(const scada::tag::ConfigHash& hash) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned HIGH_SHIFT = 4;
    constexpr std::uint8_t LOW = 0x0FU;
    std::string text;
    for (const std::uint8_t byte : hash) {
        text += DIGITS[byte >> HIGH_SHIFT];
        text += DIGITS[byte & LOW];
    }
    return text;
}

// Channel `name` of `keys` (YAML flow-map entries) with device `device`
// of unit 1 and its point `p`, holding register 1.
std::string channel(std::string_view name, std::string_view keys,
                    std::string_view device) {
    std::string text = "  - protocol: modbus\n    file: drivers/modbus/";
    text += name;
    text += ".yaml\n    channel: { name: ";
    text += name;
    text += ", ";
    text += keys;
    text += " }\n    devices:\n      - name: ";
    text += device;
    text +=
        "\n        unit_id: 1\n        points:\n"
        "          - { name: p, address: { table: holding, register: 1, "
        "type: uint16 } }\n";
    return text;
}

// One tcp channel at `port` with the held output out1 (below).
std::string held_tree(std::uint16_t port);

class ModbusProcess : public DriverProcess {
protected:
    ModbusProcess() {
        process_name = "drv-modbus";
        driver_command = "SCADA_DRV_MODBUS_COMMAND";
        driver_heartbeat_ms = false;
    }

    void SetUp() override {
        DriverProcess::SetUp();
        store_ = temp_dir() / "store";
        fs::create_directories(store_ / "versions");
    }

    void TearDown() override {
        sim_.reset();
        DriverProcess::TearDown();
    }

    // The `config_hash` of the tag set the fixture wrote last.
    std::string generation_hash() {
        std::ifstream file(tag_set_file(), std::ios::binary);
        std::string text(fs::file_size(tag_set_file()), '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        std::string detail;
        const scada::Result<scada::tag::TagSet> set =
            scada::tag::parse_tag_set_json(text, detail);
        EXPECT_TRUE(set.ok()) << detail;
        if (!set.ok()) {
            return {};
        }
        const scada::Result<scada::tag::ConfigHash> hash =
            scada::tag::config_hash(set.value(), detail);
        EXPECT_TRUE(hash.ok()) << detail;
        return hash.ok() ? hex(hash.value()) : std::string();
    }

    // Version `number` of `config_id`, made active, with the expanded file
    // of process drv-modbus made from `yaml` and its command `sources`, as
    // scada-conf writes them, for the tag set written last.
    void activate(std::string_view yaml,
                  const std::vector<std::string>& sources = {},
                  scada::confstore::VersionNumber number = 1,
                  std::string_view config_id = CONFIG_ID) {
        const fs::path dir =
            store_ / "versions" / scada::confstore::version_name(number);
        fs::create_directories(dir / "expanded");
        scada::confstore::Meta meta;
        meta.version = number;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(config_id);
        meta.config_hash = generation_hash();
        meta.expanded_format = "1";
        const scada::Result<std::string> text =
            scada::confstore::write_meta(meta);
        ASSERT_TRUE(text.ok());
        std::ofstream(dir / "meta.json") << text.value();
        std::optional<scada::conf::ExpandedConfig> file =
            scada::driver::test::expanded_of(yaml);
        if (!file.has_value()) {
            FAIL() << "no file";
        }
        file->process = process_name;
        file->config_id = std::string(config_id);
        file->config_hash = meta.config_hash;
        file->sources = sources;
        // Each output's authority entry is placed, as the writer places it.
        for (scada::conf::OutputAuthority& authority : file->authority) {
            authority.at.file = "drivers/modbus/c1.yaml";
            authority.at.line = 1;
            authority.at.column = 1;
        }
        file->process_settings.generation_change_limit = "5s";
        file->process_settings.control_attach_grace = "60s";
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::ofstream(dir / "expanded" / (process_name + ".json"))
            << expanded.value();
        // `active` is replaced by a rename, as an apply does (CS 13.5).
        const fs::path temporary = store_ / "active.tmp";
        fs::remove(temporary);
        fs::create_symlink(scada::confstore::link_target(number), temporary);
        fs::rename(temporary, store_ / "active");
    }

    // scada-modbus-sim with one listener and unit 1's holding register 1
    // at SIM_VALUE; its port, or 0 when it did not start.
    std::uint16_t start_modbus_sim() {
        const std::vector<std::uint16_t> ports = start_listeners({"gw"});
        return ports.empty() ? 0 : ports.front();
    }

    // scada-modbus-sim with a listener of each name, each with unit 1's
    // holding registers 1 (SIM_VALUE) and 2 (0); their ports in that order,
    // or nothing when it did not start.
    std::vector<std::uint16_t> start_listeners(
        const std::vector<std::string>& names) {
        const fs::path map = temp_dir() / "devices.txt";
        std::vector<std::string> args;
        {
            std::ofstream lines(map);
            for (const std::string& name : names) {
                lines << "device " << name << " 1\nset " << name
                      << " 1 holding 1 " << SIM_VALUE << " 0\n";
                args.insert(args.end(), {"--listen", name});
            }
        }
        args.insert(args.end(), {"--map", map.string()});
        std::optional<ChildProcess> sim =
            ChildProcess::start(command_from("SCADA_MODBUS_SIM_COMMAND", args));
        if (!sim.has_value()) {
            return {};
        }
        ChildProcess& child = *sim;
        if (!child.wait_for_output(
                [](std::string_view out) {
                    return out.find("ready\n") != std::string_view::npos;
                },
                WAIT_LIMIT)) {
            return {};
        }
        std::vector<std::uint16_t> ports;
        std::istringstream out(child.out());
        std::string word;
        std::string name;
        std::uint16_t port = 0;
        while (ports.size() < names.size() && out >> word >> name >> port &&
               word == "listening") {
            ports.push_back(port);
        }
        sim_.emplace(std::move(child));
        return ports.size() == names.size() ? ports
                                            : std::vector<std::uint16_t>{};
    }

    [[nodiscard]] const fs::path& store() const { return store_; }

    // d1.p and d2.p read the simulator GOOD, and the configuration of
    // `config_id_tag` is applied.
    ::testing::AssertionResult both_read_under(std::uint64_t config_id_tag) {
        for (const char* const name : {"d1.p", "d2.p"}) {
            if (!eventually(handle(name), [](const scada_value& value) {
                    return good_with(value, SIM_VALUE);
                })) {
                return ::testing::AssertionFailure() << name << " is not GOOD";
            }
        }
        if (!eventually(handle("sys.proc.drv-modbus.config_id"),
                        [config_id_tag](const scada_value& value) {
                            return value.value == config_id_tag;
                        }) ||
            read(handle("sys.proc.drv-modbus.config_state")).value != APPLIED) {
            return ::testing::AssertionFailure() << "not applied";
        }
        return ::testing::AssertionSuccess();
    }

    // The tag set with the requester `cmd`, scada-tagd, the simulator and
    // held_tree() active; then the requester of drv-modbus with out1 set to
    // MANUAL. Null (with a failure) if any of it did not happen.
    std::unique_ptr<Requester> prepare_held_tree() {
        with_requester({.sources = {"cmd"}, .tags = {{"out1.mode", "int64"}}});
        start_tagd({{.name = "c1", .tags = {"d1.p", "d1.level"}}});
        const std::uint16_t port = start_modbus_sim();
        if (port == 0) {
            ADD_FAILURE() << "no simulator";
            return nullptr;
        }
        activate(held_tree(port), {"cmd"});
        std::unique_ptr<Requester> requester =
            Requester::attach(base().string(), {"cmd"}, "modbus");
        if (requester == nullptr ||
            !requester->write_int("out1.mode", MANUAL)) {
            return nullptr;
        }
        return requester;
    }

    // d1.p reads the simulator's value GOOD.
    bool reads_the_simulator() {
        return eventually(handle("d1.p"), [](const scada_value& value) {
            return good_with(value, SIM_VALUE);
        });
    }

    // d1.p reads the simulator GOOD; d2.p, of the channel not run, is BAD
    // with NOT_INIT and c2 never connected; the configuration is applied.
    ::testing::AssertionResult runs_c1_and_not_c2() {
        if (!eventually(handle("d1.p"), [](const scada_value& value) {
                return good_with(value, SIM_VALUE);
            })) {
            return ::testing::AssertionFailure() << "d1.p is not GOOD";
        }
        if (!eventually(handle("d2.p"), [](const scada_value& value) {
                return holds(value, SCADA_QUALITY_BAD,
                             SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 0);
            })) {
            return ::testing::AssertionFailure() << "d2.p is not NOT_INIT";
        }
        if (const ::testing::AssertionResult never = never_connected("c2");
            !never) {
            return never;
        }
        if (read(handle("sys.proc.drv-modbus.config_id")).value !=
                CONFIG_ID_TAG ||
            read(handle("sys.proc.drv-modbus.config_state")).value != APPLIED) {
            return ::testing::AssertionFailure() << "not applied";
        }
        return ::testing::AssertionSuccess();
    }
    [[nodiscard]] std::string sim_out() const {
        return sim_.has_value() ? sim_->out() : std::string();
    }

private:
    fs::path store_;
    std::optional<ChildProcess> sim_;
};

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
// One tcp channel at `port`: d1.p on holding register 1 and the sbo
// setpoint out1 on d1.level, holding register 2.
std::string held_tree(std::uint16_t port) {
    return "channels:\n"
           "  - protocol: modbus\n"
           "    file: drivers/modbus/c1.yaml\n"
           "    channel: { name: c1, type: tcp, host: 127.0.0.1, port: " +
           std::to_string(port) +
           " }\n"
           "    devices:\n"
           "      - name: d1\n"
           "        unit_id: 1\n"
           "        points:\n"
           "          - { name: p, address: { table: holding, "
           "register: 1, type: uint16 } }\n"
           "          - { name: level, access: rw, storage: volatile, "
           "address: { table: holding, register: 2, type: uint16 } }\n"
           "outputs:\n"
           "  - { name: out1, area: a, safe_state: { value: 0 }, kind: "
           "setpoint, target: d1.level, no_feedback: true, sbo: true }\n";
}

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
