// Unit tests of what the executable scada-drv-modbus wires together
// (decision D-257): its process name, its command line and the transport of
// each channel.

#include "scada/drv_modbus/process.h"
#include "modbus_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/driver.h"
#include "scada/driver/transport.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::drv_modbus::test {
namespace {

// The options of `words` after the program's name, and what was written to
// the error stream.
struct Parsed {
    std::optional<ProcessOptions> options;
    std::string err;
};

Parsed parsed(std::initializer_list<const char*> words) {
    std::vector<const char*> argv{"scada-drv-modbus"};
    argv.insert(argv.end(), words.begin(), words.end());
    std::ostringstream err;
    Parsed out;
    out.options = parse_options(argv, err);
    out.err = err.str();
    return out;
}

TEST(Process, TheProcessIsDrvModbus) {
    EXPECT_TRUE(modbus_process("drv-modbus"));
    EXPECT_FALSE(modbus_process("drv-test"));
    EXPECT_FALSE(modbus_process("drv-modbus-1"));
}

// The unit's command line: the version store only.
TEST(Process, TheStoreIsRequiredAndEnough) {
    const Parsed store = parsed({"--store", "/var/lib/scada/conf"});
    if (!store.options) {
        FAIL() << store.err;
    }
    EXPECT_EQ(store.options->store_dir, "/var/lib/scada/conf");
    EXPECT_TRUE(store.options->base_dir.empty());
    EXPECT_EQ(store.options->tagd_uid, -1);
    const Parsed none = parsed({});
    EXPECT_FALSE(none.options.has_value());
    EXPECT_NE(none.err.find("--store is required"), std::string::npos);
    EXPECT_NE(none.err.find("usage:"), std::string::npos);
}

// The tag database's paths and scada-tagd's user, for tests.
TEST(Process, TheTagDatabaseOptionsAreTaken) {
    const Parsed all = parsed({"--store", "s", "--base-dir", "b",
                               "--retain-dir", "r", "--tagd-uid", "1000"});
    if (!all.options) {
        FAIL() << all.err;
    }
    EXPECT_EQ(all.options->base_dir, "b");
    EXPECT_EQ(all.options->retain_dir, "r");
    EXPECT_EQ(all.options->tagd_uid, 1000);
}

TEST(Process, AMalformedCommandLineIsRefused) {
    for (const std::initializer_list<const char*> words :
         {std::initializer_list<const char*>{"--store"},
          {"--store", ""},
          {"--store", "s", "--endpoint", "c1"},
          {"--store", "s", "--tagd-uid", "-1"},
          {"--store", "s", "--tagd-uid", "4294967296"},
          {"--store", "s", "--tagd-uid", "12x"},
          {"--store", "--help"},
          {"--store", "s", "--base-dir", "--retain-dir", "r"}}) {
        const Parsed one = parsed(words);
        EXPECT_FALSE(one.options.has_value()) << one.err;
        EXPECT_NE(one.err.find("usage:"), std::string::npos);
    }
}

TEST(Process, HelpNeedsNoStore) {
    const Parsed help = parsed({"--help"});
    if (!help.options.has_value()) {
        FAIL() << "--help refused";
    }
    EXPECT_TRUE(help.options->help);
    EXPECT_NE(usage().find("--store DIR"), std::string_view::npos);
}

// A `tcp` and an `rtu_over_tcp` channel get a TCP connection.
TEST(Process, TcpAndRtuOverTcpChannelsGetATcpTransport) {
    const driver::SystemClock clock;
    constexpr std::string_view POINT =
        "        - { name: p, address: { table: holding, register: 1 } }\n";
    for (const std::string_view keys :
         {"type: tcp, host: 127.0.0.1, port: 1502",
          "type: rtu_over_tcp, host: 127.0.0.1, port: 4001"}) {
        const Compiled runs = compile_ok(one_device(POINT, {}, keys));
        ASSERT_FALSE(runs.config.channels.empty()) << keys;
        const std::unique_ptr<driver::Transport> made =
            make_transport(runs.config.channels.front(), clock);
        EXPECT_NE(dynamic_cast<driver::TcpTransport*>(made.get()), nullptr)
            << keys;
    }
}

// The `rtu` channel of `keys` gets a serial port on /dev/serial/by-id/x
// at 9,600 bit/s with 2 stop bits and `parity`.
::testing::AssertionResult serial_port_with(const std::string& keys,
                                            driver::Parity parity) {
    const driver::SystemClock clock;
    constexpr std::string_view POINT =
        "        - { name: p, address: { table: holding, register: 1 } }\n";
    const Compiled serial = compile_ok(one_device(POINT, {}, keys));
    if (serial.config.channels.empty()) {
        return ::testing::AssertionFailure() << "no channel: " << keys;
    }
    const std::unique_ptr<driver::Transport> made =
        make_transport(serial.config.channels.front(), clock);
    const auto* port = dynamic_cast<driver::SerialTransport*>(made.get());
    if (port == nullptr) {
        return ::testing::AssertionFailure() << "no serial port: " << keys;
    }
    const driver::SerialSettings& settings = port->settings();
    constexpr std::uint32_t BAUD = 9'600;
    if (settings.device != "/dev/serial/by-id/x" || settings.baud != BAUD ||
        settings.parity != parity || settings.stop_bits != 2U) {
        return ::testing::AssertionFailure()
               << keys << ": " << settings.device << " " << settings.baud << " "
               << static_cast<int>(settings.parity) << " "
               << int{settings.stop_bits};
    }
    return ::testing::AssertionSuccess();
}

// An `rtu` channel's port is opened with its path and its character
// format: each parity, and the rate and stop bits given.
TEST(Process, ASerialChannelGetsItsPortWithItsFormat) {
    const std::array<std::pair<std::string_view, driver::Parity>, 3> parities{
        {{"none", driver::Parity::NONE},
         {"even", driver::Parity::EVEN},
         {"odd", driver::Parity::ODD}}};
    for (const auto& [word, parity] : parities) {
        EXPECT_TRUE(serial_port_with(
            "type: rtu, device: /dev/serial/by-id/x, baud: 9600, parity: " +
                std::string(word) + ", stop_bits: 2",
            parity));
    }
}

// The tests' assumption of realtime (DriverSettings::assume_realtime_for_tests,
// D-410) is no option of this program: a production command line can never
// arm 13.1's slow-call rule without SCHED_FIFO. A malformed command line.
TEST(Process, TheTestsRealtimeAssumptionIsRefused) {
    const std::array<const char*, 4> argv{"scada-drv-modbus", "--store", "s",
                                          "--assume-realtime"};
    ::testing::internal::CaptureStderr();
    const int status = run_process(argv);
    const std::string err = ::testing::internal::GetCapturedStderr();
    EXPECT_EQ(status, driver::EXIT_USAGE);
    EXPECT_NE(err.find("--assume-realtime"), std::string::npos) << err;
}

}  // namespace
}  // namespace scada::drv_modbus::test
