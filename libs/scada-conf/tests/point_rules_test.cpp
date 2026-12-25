// Stage 5: the keys of the points that need no protocol's address rules
// (configuration schemas contract 4.6 to 4.9 and 5.3; decision D-120;
// slice 7d-1 of #100).

#include "expand_cases.h"
#include "scada/conf/expand.h"
#include "scada/conf/name_pattern.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {
namespace {

// meter_a with `bit_order` and the points given, one per line from line 4.
std::string meter(std::string_view points, std::string_view more = {}) {
    return "template: meter_a\nprotocol: modbus\npoints:\n" +
           std::string(points) + "bit_order: lsb0\n" + std::string(more);
}

// The errors of `lines`, the output of `expand`.
Lines only_errors(const Lines& lines) {
    Lines found;
    for (const std::string& line : lines) {
        if (line.find(": error ") != std::string::npos) {
            found.push_back(line);
        }
    }
    return found;
}

// The errors of the tree of meter_a and the devices given (one device
// ps1.m1 by default).
Lines errors_of(const std::string& meter_text, std::string_view devices = {}) {
    Lines found;
    for (const std::string& line :
         expand({{"templates/meter_a.yaml", meter_text},
                 {"drivers/modbus/line1.yaml",
                  devices.empty() ? one_device() : channel(devices)}})) {
        if (line.find(": error ") != std::string::npos) {
            found.push_back(line);
        }
    }
    return found;
}

// --- CF-619: storage of a writable point ----------------------------------

TEST(PointRules, AWritablePointNeedsStorage) {
    EXPECT_EQ(errors_of(meter(
                  "  - { name: a, access: rw, address: { table: holding, "
                  "register: 1, type: uint16 } }\n"
                  "  - { name: b, access: wo, address: { table: holding, "
                  "register: 2, type: uint16 } }\n"
                  "  - { name: c, access: rw, storage: nvm, address: { table: "
                  "holding, register: 3, type: uint16 } }\n"
                  "  - { name: d, access: wo, storage: volatile, address: { "
                  "table: holding, register: 4, type: uint16 } }\n"
                  "  - { name: e, access: ro, address: { table: holding, "
                  "register: 5, type: uint16 } }\n"
                  "  - { name: f, address: { table: holding, register: 6, "
                  "type: uint16 } }\n")),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-619: point "
                     "\"a\" is writable and needs storage: volatile or nvm\n"
                     "  from template templates/meter_a.yaml:4:24 (point a)",
                     "drivers/modbus/line1.yaml:7:11: error CF-619: point "
                     "\"b\" is writable and needs storage: volatile or nvm\n"
                     "  from template templates/meter_a.yaml:5:24 (point b)"}));
    // An override of the instance that gives `access` is at its own line.
    EXPECT_EQ(errors_of(meter("  - { name: a, address: { table: holding, "
                              "register: 1, type: uint16 } }\n"),
                        "  - name: ps1.m1\n    template: meter_a\n"
                        "    unit_id: 1\n"
                        "    overrides: { a: { access: rw } }\n"),
              (Lines{"drivers/modbus/line1.yaml:10:31: error CF-619: point "
                     "\"a\" is writable and needs storage: volatile or nvm"}));
}

// --- CF-623: no write limit on local I/O (D-275, CS 0.22) -----------------

// A local (`io`) point refuses `write_limits`, given or as `storage: nvm`'s
// default (the owner's ruling of 2026-12-09 on #287). `volatile` without a
// limit is valid, an input is never written so its keys are not refused, a
// `wo` output is refused as an `rw` one is, and a Modbus point keeps both (the
// cap test below).
TEST(PointRules, ALocalPointCannotHaveWriteLimits) {
    const Lines found = only_errors(expand(
        {{"templates/io_a.yaml",
          "template: io_a\nprotocol: io\npoints:\n"
          "  - { name: lamp, access: rw, storage: volatile, write_limits: { "
          "max_per_day: 10 }, address: { line: 1, direction: output, "
          "at_start: hold } }\n"
          "  - { name: horn, access: rw, storage: nvm, address: { line: 2, "
          "direction: output, at_start: hold } }\n"
          "  - { name: bell, access: rw, storage: volatile, address: { line: "
          "3, direction: output, at_start: hold } }\n"
          "  - { name: knob, access: ro, storage: nvm, write_limits: { "
          "max_per_day: 10 }, address: { line: 4, direction: input } }\n"
          "  - { name: siren, access: wo, storage: volatile, write_limits: { "
          "max_per_day: 10 }, address: { line: 5, direction: output, "
          "at_start: hold } }\n"
          "  - { name: valve, access: wo, storage: nvm, address: { line: 6, "
          "direction: output, at_start: hold } }\n"},
         {"drivers/io/local.yaml",
          "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
          "devices:\n  - { name: ps1.a, template: io_a }\n"}}));
    // Each refusal at its own key, by file, line and column: the template's
    // `write_limits` map or `storage` value (D-275, the C++ review of #371).
    EXPECT_EQ(
        found,
        (Lines{"drivers/io/local.yaml:3:13: error CF-623: point \"lamp\" is "
               "local I/O and cannot have write_limits\n"
               "  from template templates/io_a.yaml:4:64 (point lamp)",
               "drivers/io/local.yaml:3:13: error CF-623: point \"horn\" is "
               "local I/O and cannot have storage: nvm, which gives it "
               "write_limits\n"
               "  from template templates/io_a.yaml:5:40 (point horn)",
               "drivers/io/local.yaml:3:13: error CF-623: point \"siren\" is "
               "local I/O and cannot have write_limits\n"
               "  from template templates/io_a.yaml:8:65 (point siren)",
               "drivers/io/local.yaml:3:13: error CF-623: point \"valve\" is "
               "local I/O and cannot have storage: nvm, which gives it "
               "write_limits\n"
               "  from template templates/io_a.yaml:9:41 (point valve)"}));
}

// One cause at three instances is one error (D-114).
TEST(PointRules, OneCauseAtManyInstancesIsOneError) {
    EXPECT_EQ(
        errors_of(meter("  - { name: a, access: rw, address: { table: "
                        "holding, register: 1, type: uint16 } }\n"),
                  "  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n"
                  "  - { name: ps1.m2, template: meter_a, unit_id: 2 }\n"
                  "  - { name: ps1.m3, template: meter_a, unit_id: 3 }\n"),
        (Lines{"drivers/modbus/line1.yaml:7:13: error CF-619: point "
               "\"a\" is writable and needs storage: volatile or nvm "
               "(and 2 more instances: ps1.m2, ps1.m3)\n"
               "  from template templates/meter_a.yaml:4:24 (point a)"}));
}

// --- CF-204: the range of write_limits.max_per_day (D-363) ---------------

// `write_limits.max_per_day` is 0 to 100,000 (CS 4.7; #136 c55.2): the
// schema refuses a larger value when the file is loaded (stage 3), at the
// template's line; 0 and 100,000 are valid.
TEST(PointRules, AtMostAHundredThousandWritesADay) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: a, access: rw, storage: nvm, write_limits: { "
            "max_per_day: 100001 }, address: { table: holding, register: 1, "
            "type: uint16 } }\n"
            "  - { name: b, access: rw, storage: nvm, write_limits: { "
            "max_per_day: 100000, min_interval: 1s }, address: { table: "
            "holding, register: 2, type: uint16 } }\n"
            "  - { name: c, access: rw, storage: volatile, write_limits: { "
            "max_per_day: 0 }, address: { table: holding, register: 3, "
            "type: uint16 } }\n")),
        (Lines{"templates/meter_a.yaml:4:71: error CF-204: "
               "points[0].write_limits.max_per_day must be between 0 and "
               "100000"}));
}

// --- CF-614: a write-only point is not read --------------------------------

TEST(PointRules, AWriteOnlyPointIsNotRead) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: a, access: wo, storage: volatile, poll_group: fast, "
            "address: { table: holding, register: 1, type: uint16 } }\n"
            "  - { name: b, access: wo, storage: volatile, logging: { "
            "policy: p }, address: { table: holding, register: 2, type: "
            "uint16 } }\n"
            "  - { name: c, access: rw, storage: volatile, poll_group: fast, "
            "address: { table: holding, register: 3, type: uint16 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-614: point \"a\" is "
               "write-only and cannot be read\n"
               "  from template templates/meter_a.yaml:4:59 (point a)",
               "drivers/modbus/line1.yaml:7:11: error CF-614: point \"b\" is "
               "write-only and cannot be read\n"
               "  from template templates/meter_a.yaml:5:56 (point b)",
               "templates/meter_a.yaml:5:66: error CF-310: logging policy "
               "\"p\" does not exist"}));
}

// --- CF-640: keep_last needs max_age -----------------------------------

TEST(PointRules, KeepLastNeedsMaxAge) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: a, on_invalid: keep_last, address: { table: "
            "holding, register: 1, type: uint16 } }\n"
            "  - { name: b, invalid_values: [ { raw: 0, action: keep_last } "
            "], address: { table: holding, register: 2, type: uint16 } }\n"
            "  - { name: c, on_invalid: keep_last, max_age: 10s, address: { "
            "table: holding, register: 3, type: uint16 } }\n"
            "  - { name: d, on_invalid: bad, address: { table: holding, "
            "register: 4, type: uint16 } }\n"
            "  - { name: e, invalid_values: [ { raw: 0, action: bad } ], "
            "address: { table: holding, register: 5, type: uint16 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-640: point \"a\": "
               "keep_last needs max_age\n"
               "  from template templates/meter_a.yaml:4:28 (point a)",
               "drivers/modbus/line1.yaml:7:11: error CF-640: point \"b\": "
               "keep_last needs max_age\n"
               "  from template templates/meter_a.yaml:5:52 (point b)"}));
}

// --- CF-611: max_age and update_period ---------------------------------

// The given `max_age`, or 3 periods of the point's group: `normal` (1 s) by
// default, `slow` (10 s), or a group of the channel.
TEST(PointRules, MaxAgeBelowTheUpdatePeriod) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: a, update_period: 5s, max_age: 2s, address: { "
            "table: holding, register: 1, type: uint16 } }\n"
            "  - { name: b, update_period: 5s, address: { table: holding, "
            "register: 2, type: uint16 } }\n"
            "  - { name: c, update_period: 5s, poll_group: slow, address: { "
            "table: holding, register: 3, type: uint16 } }\n"
            "  - { name: d, update_period: 5s, max_age: 5s, address: { "
            "table: holding, register: 4, type: uint16 } }\n"
            "  - { name: e, update_period: 3s, address: { table: holding, "
            "register: 5, type: uint16 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-611: point \"a\": "
               "max_age is shorter than the device's update period\n"
               "  from template templates/meter_a.yaml:4:44 (point a)",
               "drivers/modbus/line1.yaml:7:11: error CF-611: point \"b\": "
               "max_age is shorter than the device's update period\n"
               "  from template templates/meter_a.yaml:5:31 (point b)"}));
    // The channel's own groups replace the defaults: `normal` is 2 s here.
    const std::string groups =
        "channel:\n  name: line1\n  type: rtu\n"
        "  device: /dev/serial/by-path/platform-serial1\n  baud: 9600\n"
        "  poll_groups: { normal: { period: 2s } }\n"
        "devices:\n  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n";
    EXPECT_EQ(expand({{"templates/meter_a.yaml",
                       meter("  - { name: b, update_period: 5s, address: { "
                             "table: holding, register: 2, type: uint16 } "
                             "}\n"
                             "  - { name: c, update_period: 7s, address: { "
                             "table: holding, register: 3, type: uint16 } "
                             "}\n")},
                      {"drivers/modbus/line1.yaml", groups}}),
              (Lines{"drivers/modbus/line1.yaml:8:13: error CF-611: point "
                     "\"c\": max_age is shorter than the device's update "
                     "period\n"
                     "  from template templates/meter_a.yaml:5:31 (point c)"}));
}

// --- CF-612: companions and health points ------------------------------

TEST(PointRules, CompanionsAreReadInThePollGroup) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: x, poll_group: slow, address: { table: holding, "
            "register: 1, type: int16 } }\n"
            "  - { name: y, address: { table: holding, register: 2, type: "
            "int16 } }\n"
            "  - { name: w, access: wo, storage: volatile, address: { table: "
            "holding, register: 3, type: uint16 } }\n"
            "  - { name: a, exponent_from: { point: x, direction: multiply }, "
            "address: { table: holding, register: 4, type: int16 } }\n"
            "  - { name: b, exponent_from: { point: y, direction: multiply }, "
            "address: { table: holding, register: 5, type: int16 } }\n"
            "  - { name: c, quality_from: [ { point: self, field: [0, 1], "
            "map: { 0: good, default: bad } }, { point: w, field: [0, 1], "
            "map: { 0: good, default: bad } } ], address: { table: holding, "
            "register: 6, type: uint16 } }\n"
            "  - { name: d, source_time_from: x, address: { table: holding, "
            "register: 7, type: uint16 } }\n"
            "  - { name: e, poll_group: slow, source_time_from: x, address: "
            "{ table: holding, register: 8, type: uint16 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point \"a\": "
               "\"x\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:7:40 (point a)",
               "drivers/modbus/line1.yaml:7:11: error CF-612: point \"c\": "
               "\"w\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:9:105 (point c)",
               "drivers/modbus/line1.yaml:7:11: error CF-612: point \"d\": "
               "\"x\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:10:34 (point d)"}));
}

// A health point is in the group of every read point it applies to: one
// error per rule.
TEST(PointRules, HealthPointsAreReadInThePollGroup) {
    const std::string points =
        "  - { name: h, poll_group: slow, address: { table: holding, "
        "register: 1, type: uint16 } }\n"
        "  - { name: a, address: { table: holding, register: 2, type: uint16 "
        "} }\n"
        "  - { name: b, address: { table: holding, register: 3, type: uint16 "
        "} }\n"
        "  - { name: s1, poll_group: slow, address: { table: holding, "
        "register: 4, type: uint16 } }\n";
    EXPECT_EQ(errors_of(meter(points,
                              "health:\n  - { point: h, good_when: 0, "
                              "applies_to: all }\n")),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
                     "\"a\": \"h\" must be in poll group \"normal\"\n"
                     "  from template templates/meter_a.yaml:10:14 (point "
                     "a)"}));
    // `all` from a health point of the first read point's group: the first
    // point of another group; and a health point that is not read.
    EXPECT_EQ(errors_of(meter(points + "  - { name: w, access: wo, storage: "
                                       "volatile, address: { table: holding, "
                                       "register: 5, type: uint16 } }\n",
                              "health:\n  - { point: a, good_when: 0, "
                              "applies_to: all }\n"
                              "  - { point: w, good_when: 0, applies_to: [ "
                              "w, \"s*\" ] }\n")),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
                     "\"h\": \"a\" must be in poll group \"slow\"\n"
                     "  from template templates/meter_a.yaml:11:14 (point "
                     "h)",
                     "drivers/modbus/line1.yaml:7:11: error CF-612: point "
                     "\"s1\": \"w\" must be in poll group \"slow\"\n"
                     "  from template templates/meter_a.yaml:12:14 (point "
                     "s1)"}));
    // A pattern that names only points of its group.
    EXPECT_EQ(errors_of(meter(points,
                              "health:\n  - { point: h, good_when: 0, "
                              "applies_to: [ \"s*\" ] }\n")),
              Lines{});
    EXPECT_EQ(errors_of(meter(points,
                              "health:\n  - { point: h, good_when: 0, "
                              "applies_to: [ s1, b ] }\n")),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
                     "\"b\": \"h\" must be in poll group \"normal\"\n"
                     "  from template templates/meter_a.yaml:10:14 (point "
                     "b)"}));
}

// --- CF-613: states of a double point ----------------------------------

TEST(PointRules, ADoublePointOfAFieldOrAnIntegerNeedsStates) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: a, kind: double_point, address: { table: holding, "
            "register: 1, field: [0, 1] } }\n"
            "  - { name: b, kind: double_point, address: { table: holding, "
            "register: 2, type: uint16 } }\n"
            "  - { name: c, kind: double_point, states: { 0: 0, 1: 1, 2: 2, "
            "3: 3 }, address: { table: holding, register: 3, type: uint16 } "
            "}\n"
            "  - { name: d, kind: double_point, address: { on: { table: "
            "holding, register: 4, bit: 4 }, off: { table: holding, register: "
            "4, bit: 5 } } }\n"
            "  - { name: e, kind: double_point, address: { on: { table: "
            "coil, register: 5 }, off: { table: coil, register: 6 } } }\n"
            // A written double point writes its codes by its encoding.
            "  - { name: f, kind: double_point, access: wo, storage: "
            "volatile, address: { table: holding, register: 7, type: uint16 "
            "} }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-613: point \"a\": "
               "states must be given\n"
               "  from template templates/meter_a.yaml:4:22 (point a)",
               "drivers/modbus/line1.yaml:7:11: error CF-613: point \"b\": "
               "states must be given\n"
               "  from template templates/meter_a.yaml:5:22 (point b)"}));
}

// --- CF-616: identity checks -------------------------------------------

TEST(PointRules, AnIdentityCheckReadsItsPoint) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: model, address: { table: holding, register: 1, type: "
            "uint16 } }\n"
            "  - { name: w, access: wo, storage: volatile, address: { table: "
            "holding, register: 2, type: uint16 } }\n",
            "identify:\n  - { point: model, equals: 7 }\n"
            "  - { point: w, equals: 7 }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-616: identity check "
               "2 of \"ps1.m1\": point \"w\" is not read\n"
               "  from template templates/meter_a.yaml:9:14 (identify)"}));
}

// --- CF-618: bit_order -------------------------------------------------

// Once per device, at the template's first point that uses a bit; not for a
// template that gives `bit_order`.
TEST(PointRules, BitsNeedBitOrder) {
    const std::string points =
        "template: meter_a\nprotocol: modbus\npoints:\n"
        "  - { name: a, address: { table: holding, register: 1, type: uint16 "
        "} }\n"
        "  - { name: b, address: { table: holding, register: 2, bit: 3 } }\n"
        "  - { name: c, address: { table: holding, register: 3, field: [0, "
        "3] } }\n";
    EXPECT_EQ(errors_of(points),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order\n"
                     "  from template templates/meter_a.yaml:5:61 (point b)"}));
    EXPECT_EQ(errors_of(points + "bit_order: msb0\n"), Lines{});
    // A device without a template: no level gives `bit_order`, and the
    // device is named (M3 of the review of #174).
    EXPECT_EQ(errors_of(points + "bit_order: msb0\n",
                        "  - name: ps1.m1\n    unit_id: 1\n"
                        "    points:\n"
                        "      - { name: b, address: { table: holding, "
                        "register: 2, bit: 3 } }\n"),
              (Lines{"drivers/modbus/line1.yaml:10:65: error CF-618: template "
                     "\"ps1.m1\" uses bits and needs bit_order"}));
    // `bits` and a quality rule's field count too.
    EXPECT_EQ(errors_of("template: meter_a\nprotocol: modbus\npoints:\n"
                        "  - { name: s, address: { table: holding, register: "
                        "1, type: uint16 }, bits: { 0: { name: hot } } }\n"),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order\n"
                     "  from template templates/meter_a.yaml:4:78 (point s)"}));
    EXPECT_EQ(errors_of("template: meter_a\nprotocol: modbus\npoints:\n"
                        "  - { name: s, quality_from: [ { point: self, bit: "
                        "1, map: { 0: good, default: bad } } ], address: { "
                        "table: holding, register: 1, type: uint16 } }\n"),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order\n"
                     "  from template templates/meter_a.yaml:4:52 (point s)"}));
}

// --- The review of #174 ------------------------------------------------

// M3: every use of a bit in the expanded device needs `bit_order`: an
// instance's own bit point, a double point's `on` or `fault` part, a health
// rule's `good_when` and an identity check's address.
TEST(PointRules, EveryUseOfABitNeedsBitOrder) {
    const std::string plain =
        "template: meter_a\nprotocol: modbus\npoints:\n"
        "  - { name: a, address: { table: holding, register: 1, type: uint16 "
        "} }\n";
    EXPECT_EQ(errors_of(plain,
                        "  - name: ps1.m1\n    template: meter_a\n"
                        "    unit_id: 1\n    points:\n"
                        "      - { name: b, address: { table: holding, "
                        "register: 2, bit: 3 } }\n"),
              (Lines{"drivers/modbus/line1.yaml:11:65: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order"}));
    EXPECT_EQ(errors_of(plain +
                        "  - { name: d, kind: double_point, address: { on: { "
                        "table: holding, register: 5, bit: 1 }, off: { table: "
                        "coil, register: 6 } } }\n"),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order\n"
                     "  from template templates/meter_a.yaml:5:87 (point d)"}));
    EXPECT_EQ(
        errors_of(plain +
                  "  - { name: d, kind: double_point, address: { on: { "
                  "table: coil, register: 5 }, off: { table: coil, "
                  "register: 6 }, fault: { table: holding, register: 7, "
                  "bit: 2 } } }\n"),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
               "\"meter_a\" uses bits and needs bit_order\n"
               "  from template templates/meter_a.yaml:5:159 (point d)"}));
    EXPECT_EQ(errors_of(plain + "health:\n  - { point: a, good_when: { field: "
                                "[0, 1], equals: 0 }, applies_to: all }\n"),
              (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
                     "\"meter_a\" uses bits and needs bit_order\n"
                     "  from template templates/meter_a.yaml:6:37 (health)"}));
    EXPECT_EQ(
        errors_of(plain + "identify:\n  - { address: { table: holding, "
                          "register: 9, bit: 4 }, equals: 1 }\n"),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
               "\"meter_a\" uses bits and needs bit_order\n"
               "  from template templates/meter_a.yaml:6:52 (identify)"}));
}

// M1, M2: a `wo` point's `logging: none` and `alarms: []` say nothing, and
// keys only a `defaults` map gives are not the point's; an override is.
TEST(PointRules, WriteOnlyKeysThatAreNotThePoints) {
    const std::string write_only =
        "  - { name: w, access: wo, storage: volatile, logging: none, alarms: "
        "[], address: { table: holding, register: 1, type: uint16 } }\n";
    EXPECT_EQ(errors_of(meter(write_only)), Lines{});
    EXPECT_EQ(errors_of(meter(write_only,
                              "defaults: { poll_group: slow, logging: { "
                              "mode: on_change, raw_retention: 1d } }\n")),
              Lines{});
    EXPECT_EQ(errors_of(meter(write_only),
                        "  - name: ps1.m1\n    template: meter_a\n"
                        "    unit_id: 1\n"
                        "    defaults: { poll_group: slow }\n"),
              Lines{});
    EXPECT_EQ(errors_of(meter(write_only),
                        "  - name: ps1.m1\n    template: meter_a\n"
                        "    unit_id: 1\n"
                        "    overrides: { w: { poll_group: slow } }\n"),
              (Lines{"drivers/modbus/line1.yaml:10:35: error CF-614: point "
                     "\"w\" is write-only and cannot be read"}));
}

// S1 and S2: the rules of read values do not apply to a `wo` point: its
// `keep_last` from `defaults`, its `max_age` and its companions.
TEST(PointRules, ReadRulesSkipWriteOnlyPoints) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: x, poll_group: slow, address: { table: holding, "
            "register: 1, type: int16 } }\n"
            "  - { name: w, access: wo, storage: volatile, update_period: 5s, "
            "max_age: 1s, exponent_from: { point: x, direction: multiply }, "
            "address: { table: holding, register: 2, type: int16 } }\n",
            "defaults: { on_invalid: keep_last, max_age: 10s }\n")),
        Lines{});
    // A `wo` companion in the reading point's group is still not read.
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: w, access: wo, storage: volatile, address: { table: "
            "holding, register: 1, type: int16 } }\n"
            "  - { name: a, exponent_from: { point: w, direction: multiply }, "
            "address: { table: holding, register: 2, type: int16 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point \"a\": "
               "\"w\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:5:40 (point a)"}));
}

// S2: health rules. A `wo` point a rule names is not read and not checked;
// a `wo` health point in the group serves none; the first by name of the
// listed names and of the points of `all` is named.
TEST(PointRules, HealthRulesAndWriteOnlyPoints) {
    const std::string points =
        "  - { name: z, address: { table: holding, register: 1, type: uint16 "
        "} }\n"
        "  - { name: b, address: { table: holding, register: 2, type: uint16 "
        "} }\n"
        "  - { name: w, access: wo, storage: volatile, address: { table: "
        "holding, register: 3, type: uint16 } }\n"
        "  - { name: h, poll_group: fast, address: { table: holding, "
        "register: 4, type: uint16 } }\n";
    EXPECT_EQ(errors_of(meter(points,
                              "health:\n  - { point: h, good_when: 0, "
                              "applies_to: [ w ] }\n")),
              Lines{});
    EXPECT_EQ(
        errors_of(meter(points,
                        "health:\n  - { point: h, good_when: 0, "
                        "applies_to: [ z, b ] }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
               "\"b\": \"h\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:10:14 (point b)"}));
    EXPECT_EQ(
        errors_of(meter(points,
                        "health:\n  - { point: h, good_when: 0, "
                        "applies_to: all }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
               "\"b\": \"h\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:10:14 (point b)"}));
    // A `wo` health point in the points' group does not serve them.
    EXPECT_EQ(
        errors_of(meter(points,
                        "health:\n  - { point: w, good_when: 0, "
                        "applies_to: [ b ] }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point "
               "\"b\": \"w\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:10:14 (point b)"}));
}

// S2: a `parts` double point needs `states`; the shapes of two bits do not,
// and outside Modbus there is no such rule.
TEST(PointRules, StatesOfMoreShapes) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: p, kind: double_point, address: { table: holding, "
            "parts: [ { register: 2 }, { register: 1 } ], type: uint32 } }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-613: point \"p\": "
               "states must be given\n"
               "  from template templates/meter_a.yaml:4:22 (point p)"}));
    // `on` and `off` make it the two-bit shape, whose `states` has a
    // default (A.2), whatever else the address gives.
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: d, kind: double_point, address: { table: holding, "
            "register: 7, type: uint16, on: { table: holding, register: 8, "
            "bit: 1 }, off: { table: holding, register: 8, bit: 2 } } }\n")),
        Lines{});
    EXPECT_EQ(only_errors(expand(
                  {{"templates/sensor_a.yaml",
                    "template: sensor_a\nprotocol: io\npoints:\n"
                    "  - { name: pos, kind: double_point, address: { line: 1, "
                    "direction: input } }\n"},
                   {"drivers/io/local.yaml",
                    "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
                    "devices:\n  - { name: ps1.s1, template: sensor_a }\n"}})),
              Lines{});
}

// S2: a device given twice (CF-303) is checked once; a channel's groups
// replace the defaults, so `slow` is not one of them.
TEST(PointRules, DevicesTwiceAndTheChannelsGroups) {
    const std::string writable = meter(
        "  - { name: c, access: rw, address: { table: holding, "
        "register: 1, type: uint16 } }\n");
    const Lines twice =
        errors_of(writable,
                  "  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n"
                  "  - { name: ps1.m1, template: meter_a, unit_id: 2 }\n");
    EXPECT_EQ(std::ranges::count_if(twice,
                                    [](const std::string& line) {
                                        return line.find("CF-619") !=
                                               std::string::npos;
                                    }),
              1);
    for (const std::string& line : twice) {
        EXPECT_EQ(line.find("more instance"), std::string::npos) << line;
    }
    const std::string groups =
        "channel:\n  name: line1\n  type: rtu\n"
        "  device: /dev/serial/by-path/platform-serial1\n  baud: 9600\n"
        "  poll_groups: { normal: { period: 2s } }\n"
        "devices:\n  - { name: ps1.m1, template: meter_a, unit_id: 1 }\n";
    for (const std::string& line :
         expand({{"templates/meter_a.yaml",
                  meter("  - { name: s, poll_group: slow, update_period: 40s, "
                        "address: { table: holding, register: 1, type: "
                        "uint16 } }\n")},
                 {"drivers/modbus/line1.yaml", groups}})) {
        EXPECT_EQ(line.find("CF-611"), std::string::npos) << line;
    }
}

// --- The delta check of #174 ------------------------------------------

// P29: the first unserved point by name across a rule's listed names and
// patterns.
TEST(PointRules, TheFirstUnservedAcrossNamesAndPatterns) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: h, poll_group: fast, address: { table: holding, "
            "register: 1, type: uint16 } }\n"
            "  - { name: zz, address: { table: holding, register: 2, type: "
            "uint16 } }\n"
            "  - { name: bb, address: { table: holding, register: 3, type: "
            "uint16 } }\n"
            "  - { name: cc, address: { table: holding, register: 4, type: "
            "uint16 } }\n",
            "health:\n  - { point: h, good_when: 0, applies_to: [ zz, \"c*\", "
            "\"b*\" ] }\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point \"bb\": "
               "\"h\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:10:14 (point bb)"}));
}

// The first by name across the unserved groups: `ab` of `normal` before
// `zb` of `slow`.
TEST(PointRules, TheFirstUnservedAcrossGroups) {
    EXPECT_EQ(
        errors_of(meter(
            "  - { name: h, poll_group: fast, address: { table: holding, "
            "register: 1, type: uint16 } }\n"
            "  - { name: zb, poll_group: slow, address: { table: holding, "
            "register: 2, type: uint16 } }\n"
            "  - { name: ab, address: { table: holding, register: 3, type: "
            "uint16 } }\n",
            "health:\n  - { point: h, good_when: 0, applies_to: [ \"*b\" ] "
            "}\n")),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-612: point \"ab\": "
               "\"h\" must be in poll group \"normal\"\n"
               "  from template templates/meter_a.yaml:9:14 (point ab)"}));
}

// N14: a plain health rule after one whose `good_when` has a field does not
// hide the field.
TEST(PointRules, AFieldOfAnEarlierHealthRule) {
    EXPECT_EQ(
        errors_of("template: meter_a\nprotocol: modbus\npoints:\n"
                  "  - { name: a, address: { table: holding, register: 1, "
                  "type: uint16 } }\n"
                  "health:\n"
                  "  - { point: a, good_when: { field: [0, 1], equals: 0 }, "
                  "applies_to: all }\n"
                  "  - { point: a, good_when: 0, applies_to: all }\n"),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-618: template "
               "\"meter_a\" uses bits and needs bit_order\n"
               "  from template templates/meter_a.yaml:6:37 (health)"}));
}

// N17: `keep_last` on a `wo` point, with no `max_age`, gives no error.
TEST(PointRules, KeepLastOnAWriteOnlyPoint) {
    EXPECT_EQ(errors_of(meter("  - { name: w, access: wo, storage: volatile, "
                              "on_invalid: keep_last, address: { table: "
                              "holding, register: 1, type: uint16 } }\n")),
              Lines{});
}

// --- CF-617: at most 16 health rules apply to one point (D-204) ----------

// Points a, b and h, all in `normal`, and the health rules given, one a
// line from line 9: the 17th is on line 25.
std::string ruled_meter(const std::vector<std::string>& applies_to) {
    std::string rules = "health:\n";
    for (const std::string& scope : applies_to) {
        rules += "  - { point: h, good_when: 0, applies_to: " + scope + " }\n";
    }
    return meter(
        "  - { name: a, address: { table: holding, register: 1, type: "
        "uint16 } }\n"
        "  - { name: b, address: { table: holding, register: 2, type: "
        "uint16 } }\n"
        "  - { name: h, address: { table: holding, register: 3, type: "
        "uint16 } }\n",
        rules);
}

// The limit of 4.9, and the rules of each kind of the test below.
constexpr std::size_t HEALTH_RULE_LIMIT = 16;
constexpr std::size_t ALL_RULES = 8;
constexpr std::size_t RULES_OF_EACH = 4;

// `count` copies of `scope`.
std::vector<std::string> times(std::size_t count, const std::string& scope) {
    return std::vector<std::string>(count, scope);
}

// `all`, names and patterns count alike: 16 rules on `a` pass, and the
// 17th is CF-617 at its `applies_to`, for the first such point by name.
TEST(PointRules, SixteenHealthRulesOnAPointPassAndSeventeenDoNot) {
    std::vector<std::string> sixteen = times(ALL_RULES, "all");
    for (const std::string& scope : times(RULES_OF_EACH, "[ a ]")) {
        sixteen.push_back(scope);
    }
    for (const std::string& scope : times(RULES_OF_EACH, "[ \"a*\" ]")) {
        sixteen.push_back(scope);
    }
    EXPECT_EQ(errors_of(ruled_meter(sixteen)), Lines{});
    std::vector<std::string> seventeen = sixteen;
    seventeen.emplace_back("[ \"?\" ]");
    EXPECT_EQ(
        errors_of(ruled_meter(seventeen)),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-617: point "
               "\"a\": more than 16 health rules apply to it\n"
               "  from template templates/meter_a.yaml:25:43 (point a)"}));
}

// The point named is the first by name that goes over 16, not one that
// has exactly 16: `a` has 16 rules, `b` reaches 17 (the review of #245).
TEST(PointRules, ThePointNamedIsTheFirstOverSixteen) {
    std::vector<std::string> rules = times(HEALTH_RULE_LIMIT, "[ a ]");
    for (const std::string& scope : times(HEALTH_RULE_LIMIT + 1, "[ b ]")) {
        rules.push_back(scope);
    }
    const Lines errors = errors_of(ruled_meter(rules));
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_NE(errors.front().find("error CF-617: point \"b\": more than 16 "
                                  "health rules apply to it"),
              std::string::npos)
        << errors.front();
}

// The pattern memo belongs to one device (the review of #245): its places
// index that device's names. A device of eleven points, then one of two,
// both with the rule `[ "p*" ]`: the second must take its own `p0` and
// `p1`, whose poll group is not the health point's (CF-612), and never the
// first device's places, which pass its points (out of bounds under the
// library's assertions and the address sanitizer).
TEST(PointRules, ThePatternMemoBelongsToOneDevice) {
    std::string big = "template: big\nprotocol: modbus\npoints:\n";
    constexpr int BIG_POINTS = 10;
    for (int i = 0; i < BIG_POINTS; ++i) {
        big +=
            "  - { name: p" + std::to_string(i) +
            ", address: { table: holding, register: " + std::to_string(i + 1) +
            ", type: uint16 } }\n";
    }
    big +=
        "  - { name: h, address: { table: holding, register: 100, type: "
        "uint16 } }\n"
        "health:\n  - { point: h, good_when: 0, applies_to: [ \"p*\" ] }\n";
    const std::string small =
        "template: small\nprotocol: modbus\npoints:\n"
        "  - { name: h, poll_group: fast, address: { table: holding, "
        "register: 1, type: uint16 } }\n"
        "  - { name: p0, address: { table: holding, register: 2, type: "
        "uint16 } }\n"
        "  - { name: p1, address: { table: holding, register: 3, type: "
        "uint16 } }\n"
        "health:\n  - { point: h, good_when: 0, applies_to: [ \"p*\" ] }\n";
    Lines errors;
    for (const std::string& line :
         expand({{"templates/big.yaml", big},
                 {"templates/small.yaml", small},
                 {"drivers/modbus/line1.yaml",
                  channel("  - { name: ps1.big, template: big, unit_id: 1 }\n"
                          "  - { name: ps1.small, template: small, unit_id: "
                          "2 }\n")}})) {
        if (line.find(": error ") != std::string::npos) {
            errors.push_back(line);
        }
    }
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_NE(errors.front().find("error CF-612: point \"p0\": \"h\" must be "
                                  "in poll group \"normal\""),
              std::string::npos)
        << errors.front();
}

// A point named more than once by one rule counts once.
TEST(PointRules, APointNamedTwiceByOneRuleCountsOnce) {
    EXPECT_EQ(errors_of(ruled_meter(
                  times(HEALTH_RULE_LIMIT, "[ a, a, \"a*\", \"?\", \"a*\" ]"))),
              Lines{});
}

// Once per device, at the 17th rule, however many follow.
TEST(PointRules, TooManyHealthRulesIsOneErrorPerDevice) {
    EXPECT_EQ(
        errors_of(ruled_meter(times(HEALTH_RULE_LIMIT + 4, "all"))),
        (Lines{"drivers/modbus/line1.yaml:7:11: error CF-617: point "
               "\"a\": more than 16 health rules apply to it\n"
               "  from template templates/meter_a.yaml:25:43 (point a)"}));
}

// A rule applies to the points it names whatever their access: a `wo`
// point counts too.
TEST(PointRules, HealthRulesCountOnAWriteOnlyPoint) {
    std::string rules = "health:\n";
    for (std::size_t rule = 0; rule <= HEALTH_RULE_LIMIT; ++rule) {
        rules += "  - { point: h, good_when: 0, applies_to: [ w ] }\n";
    }
    const Lines errors = errors_of(
        meter("  - { name: h, address: { table: holding, register: 1, type: "
              "uint16 } }\n"
              "  - { name: w, access: wo, storage: volatile, address: { table: "
              "holding, register: 2, type: uint16 } }\n",
              rules));
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_NE(errors.front().find("error CF-617: point \"w\": more than 16 "
                                  "health rules apply to it"),
              std::string::npos)
        << errors.front();
}

// A random text of 1 to `longest` characters of `chars`.
std::string random_text(std::mt19937& random, std::string_view chars,
                        int longest) {
    std::uniform_int_distribution<int> length(1, longest);
    std::uniform_int_distribution<std::size_t> pick(0, chars.size() - 1);
    std::string made;
    for (int i = length(random); i > 0; --i) {
        made.push_back(chars[pick(random)]);
    }
    return made;
}

// The places of the names `pattern` matches, every name compared, and the
// work that takes.
std::vector<std::size_t> full_scan(std::string_view pattern,
                                   std::span<const std::string_view> names,
                                   std::uint64_t& work) {
    std::vector<std::size_t> found;
    for (std::size_t index = 0; index < names.size(); ++index) {
        std::uint64_t steps = 0;
        if (matches_name_pattern(pattern, names[index], steps)) {
            found.push_back(index);
        }
        work += RUN_TIME_NAME_WORK + steps;
    }
    return found;
}

// Prefix narrowing gives the same points as matching every name (D-204):
// random sorted names and random patterns over a small alphabet with
// segments, `*` and `?`, against a full scan with the same matcher; and it
// never compares more names than the full scan. Deterministic: a fixed
// seed, as tests must be.
TEST(PointRules, PrefixNarrowingMatchesAsAFullScan) {
    constexpr unsigned SEED = 245;
    constexpr int ROUNDS = 300;
    constexpr int MAX_NAMES = 60;
    constexpr int MAX_NAME_LENGTH = 6;
    constexpr int MAX_PATTERN_LENGTH = 5;
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937 random(SEED);
    std::uniform_int_distribution<int> count(1, MAX_NAMES);
    for (int round = 0; round < ROUNDS; ++round) {
        std::set<std::string> unique;
        for (int i = count(random); i > 0; --i) {
            unique.insert(random_text(random, "ab1.", MAX_NAME_LENGTH));
        }
        const std::vector<std::string> owned(unique.begin(), unique.end());
        const std::vector<std::string_view> names(owned.begin(), owned.end());
        const std::string pattern =
            random_text(random, "ab1.*?", MAX_PATTERN_LENGTH);
        std::uint64_t full_work = 0;
        const std::vector<std::size_t> full =
            full_scan(pattern, names, full_work);
        std::uint64_t work = 0;
        const std::optional<std::vector<std::size_t>> narrowed =
            match_sorted_names(pattern, names, work, UINT64_MAX);
        ASSERT_TRUE(narrowed.has_value());
        EXPECT_EQ(*narrowed, full) << pattern;
        EXPECT_LE(work, full_work) << pattern;
    }
}

}  // namespace
}  // namespace scada::conf
