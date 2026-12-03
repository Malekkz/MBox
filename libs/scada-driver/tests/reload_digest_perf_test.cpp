// The reload digests' cost on a tree made to be slow for them (the
// committee's B1 on PR 266): a device with a 20,000-entry `enums` table and
// 2,000 outputs. Each output's digest reads the table's digest, hashed once
// per device, never the table itself; hashing it per output took 23 s.

#include "compile_fixture.h"
#include "scada/conf/expand.h"
#include "scada/driver/compiled.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <iostream>
#include <string>

namespace scada::driver {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the tree's sizes

constexpr std::size_t ENUM_ENTRIES = 20'000;
constexpr std::size_t OUTPUTS = 2'000;
// The gate: well above the measured time, far below the 23 s of B1.
constexpr std::chrono::milliseconds LIMIT{2'000};

std::string big_enum_tree() {
    std::string text =
        "channels:\n"
        "  - protocol: modbus\n"
        "    file: drivers/modbus/c1.yaml\n"
        "    channel: { name: c1, type: tcp }\n"
        "    devices:\n"
        "      - name: d1\n"
        "        unit_id: 1\n"
        "        enums:\n"
        "          big: {";
    for (std::size_t index = 0; index < ENUM_ENTRIES; ++index) {
        text += (index == 0 ? " " : ", ") + std::to_string(index) + ": s" +
                std::to_string(index);
    }
    text += " }\n        points:\n";
    for (std::size_t index = 0; index < OUTPUTS; ++index) {
        text += "          - { name: p" + std::to_string(index) +
                ", access: rw, storage: volatile, address: { table: holding, "
                "register: " +
                std::to_string(index) + ", type: uint16 } }\n";
    }
    text += "outputs:\n";
    for (std::size_t index = 0; index < OUTPUTS; ++index) {
        text += "  - { name: o" + std::to_string(index) +
                ", area: a, safe_state: hold, kind: setpoint, target: d1.p" +
                std::to_string(index) + ", no_feedback: true }\n";
    }
    return text;
}

TEST(ReloadDigestPerf, ALargeEnumTableIsHashedOncePerDevice) {
    const std::string tree = big_enum_tree();
    const auto start = std::chrono::steady_clock::now();
    const test::Compiled compiled = test::compile_yaml(
        tree, nullptr, conf::MAX_HEALTH_PATTERN_WORK, test::loader_limits());
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    ASSERT_TRUE(compiled.status.ok()) << test::joined(compiled.errors);
    ASSERT_EQ(compiled.config.channels.at(0).devices.at(0).outputs.size(),
              OUTPUTS);
    std::cout << ENUM_ENTRIES << " enum entries, " << OUTPUTS
              << " outputs: parse and compile " << took.count() << " ms\n";
    EXPECT_LE(took, LIMIT);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::driver
