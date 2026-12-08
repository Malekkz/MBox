// Unit tests of what the executable scada-drv-modbus wires together
// (decision D-257): its process name, its command line and the transport of
// each channel.

#include "scada/drv_modbus/process.h"
#include "modbus_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
#include "scada/driver/transport.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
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

// A `tcp` channel gets a TCP connection; an `rtu` or `rtu_over_tcp` one,
// which the compile disables until #106, gets none (D-244).
TEST(Process, OnlyATcpChannelGetsATransport) {
    const driver::SystemClock clock;
    const Compiled tcp = compile_ok(one_device(
        "        - { name: p, address: { table: holding, register: 1 } }\n", {},
        "type: tcp, host: 127.0.0.1, port: 1502"));
    ASSERT_FALSE(tcp.config.channels.empty());
    const std::unique_ptr<driver::Transport> made =
        make_transport(tcp.config.channels.front(), clock);
    EXPECT_NE(dynamic_cast<driver::TcpTransport*>(made.get()), nullptr);
    for (const std::string_view keys :
         {"type: rtu, device: /dev/serial/by-id/x",
          "type: rtu_over_tcp, host: 127.0.0.1, port: 4001"}) {
        const Compiled other = compile_ok(one_device(
            "        - { name: p, address: { table: holding, register: 1 } }\n",
            {}, keys));
        ASSERT_FALSE(other.config.channels.empty());
        EXPECT_EQ(make_transport(other.config.channels.front(), clock), nullptr)
            << keys;
    }
}

}  // namespace
}  // namespace scada::drv_modbus::test
