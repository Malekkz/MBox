// The Modbus driver process (issue #105, slice e-1; decision D-257):
// scada-drv-modbus --store against scada-tagd and scada-modbus-sim, with a
// store written as scada-conf writes it. A `tcp` channel runs; an
// `rtu_over_tcp` channel is bound but not run until #106 (D-244).

#include "compile_fixture.h"
#include "driver_fixture.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGTERM is POSIX's, declared here

namespace scada::test::driver_it {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view CONFIG_ID =
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
constexpr std::uint64_t CONFIG_ID_TAG = 0xCCCC'CCCC'CCCC'CCCCU;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
// `config_state` APPLIED (DI 11.1).
constexpr std::uint64_t APPLIED = 1;
// What the simulator holds at unit 1, holding register 1.
constexpr std::int64_t SIM_VALUE = 42;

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

class ModbusProcess : public DriverProcess {
protected:
    ModbusProcess() {
        process_ = "drv-modbus";
        driver_command_ = "SCADA_DRV_MODBUS_COMMAND";
        driver_heartbeat_ms_ = false;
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

    // Version 1, active, with the expanded file of process drv-modbus
    // made from `yaml`, as scada-conf writes them.
    void activate(std::string_view yaml) {
        const fs::path dir =
            store_ / "versions" / scada::confstore::version_name(1);
        fs::create_directories(dir / "expanded");
        scada::confstore::Meta meta;
        meta.version = 1;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(CONFIG_ID);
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
        file->process = process_;
        file->config_id = std::string(CONFIG_ID);
        file->config_hash = meta.config_hash;
        file->process_settings.generation_change_limit = "5s";
        file->process_settings.control_attach_grace = "60s";
        ASSERT_TRUE(scada::conf::resolve_process_settings(
            file->process_settings, file->process));
        const scada::Result<std::string> expanded =
            scada::conf::write_expanded_config(*file);
        ASSERT_TRUE(expanded.ok()) << expanded.status().message();
        std::ofstream(dir / "expanded" / (process_ + ".json"))
            << expanded.value();
        fs::create_symlink(scada::confstore::link_target(1), store_ / "active");
    }

    // scada-modbus-sim with one listener and unit 1's holding register 1
    // at SIM_VALUE; its port, or 0 when it did not start.
    std::uint16_t start_modbus_sim() {
        const fs::path map = temp_dir() / "devices.txt";
        std::ofstream(map) << "device gw 1\nset gw 1 holding 1 " << SIM_VALUE
                           << "\n";
        std::optional<ChildProcess> sim =
            ChildProcess::start(command_from("SCADA_MODBUS_SIM_COMMAND",
                                             {"--listen", "gw", "--map",
                                              map.string()}));
        if (!sim.has_value() ||
            !sim->wait_for_output(
                [](std::string_view out) {
                    return out.find("ready\n") != std::string_view::npos;
                },
                WAIT_LIMIT)) {
            return 0;
        }
        std::istringstream out(sim->out());
        std::string word;
        std::string name;
        std::uint16_t port = 0;
        out >> word >> name >> port;
        sim_.emplace(std::move(*sim));
        return word == "listening" ? port : 0;
    }

    [[nodiscard]] const fs::path& store() const { return store_; }

private:
    fs::path store_;
    std::optional<ChildProcess> sim_;
};

// The executable runs its configuration from the store: the `tcp` channel
// reads the simulator, and the `rtu_over_tcp` channel is disabled with the
// protocol's reason (D-244): BAD with NOT_INIT, never connected, one
// WARNING record at the start. A stop ends it with exit 0.
TEST_F(ModbusProcess, ATcpChannelRunsAndAnRtuChannelIsNotRun) {
    start_tagd({{.name = "c1", .tags = {"d1.p"}},
                {.name = "c2", .tags = {"d2.p"}}});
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
    EXPECT_TRUE(eventually(handle("d1.p"), [](const scada_value& value) {
        return good_with(value, SIM_VALUE);
    })) << driver->err();
    EXPECT_TRUE(eventually(handle("d2.p"), [](const scada_value& value) {
        return holds(value, SCADA_QUALITY_BAD,
                     SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, 0);
    })) << driver->err();
    EXPECT_TRUE(never_connected("c2")) << driver->err();
    EXPECT_EQ(read(handle("sys.proc.drv-modbus.config_id")).value,
              CONFIG_ID_TAG);
    EXPECT_EQ(read(handle("sys.proc.drv-modbus.config_state")).value, APPLIED);
    EXPECT_TRUE(stops_cleanly(*driver));
    EXPECT_TRUE(has(driver->err(),
                    R"(MESSAGE_ID="driver-channel-not-run" CHANNEL="c2" )"
                    R"(REASON="RTU framing is not supported by this build )"
                    R"(until #106")"))
        << driver->err();
}

}  // namespace
}  // namespace scada::test::driver_it
