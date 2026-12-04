#ifndef SCADA_TESTS_INTEGRATION_REFERENCE_LOAD_H
#define SCADA_TESTS_INTEGRATION_REFERENCE_LOAD_H

// The reference load of reference 15.2 for a driver (D-223): 50,000 points
// over 10 channels, as test 2's tag reference load has 50,000 tags over 10
// owners. Each channel has 30 devices of the test protocol, which its
// simulator serves: 20 of 167 points and 10 of 166, so 5,000 a channel.
// The points mix the kinds a site's tree carries (the committee on PR 277),
// with names as a site writes them, not padded:
// - 60 holding registers (uint16, read only, `normal`), the first 30 with
//   an engineering `range` (what percentage deadbands are taken of) and a
//   unit;
// - 20 float32 holding registers (two registers each, `normal`), scaled;
// - 10 status words (uint16, `normal`) with two named bits each: a BOOL
//   tag per bit beside the word's own;
// - 10 strings of 8 bytes (four registers each, `slow`);
// - 40 input registers (int16) in the `fast` group;
// - the rest (27 or 26) read-write holding registers (`storage:
//   volatile`, with write limits) in the `slow` group, the first of which
//   is the target of the channel's one output on its first device: an SBO
//   setpoint with limits (10 outputs).
// The fixture of the reload's performance test and of the measure of the
// memory bound (D-223); #108 reuses it for the phase-2 acceptance.

#include "driver_fixture.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it::reference {

inline constexpr std::size_t CHANNELS = 10;
inline constexpr std::size_t DEVICES = 30;  // a channel
inline constexpr std::size_t POINTS = 50'000;
// A device's points of each kind, and their first holding registers.
inline constexpr std::size_t HOLDING = 60;  // uint16, read only
inline constexpr std::size_t RANGED = 30;   // of those, with a range
inline constexpr std::size_t FLOATS = 20;   // float32, two registers
inline constexpr std::size_t WORDS = 10;    // status words with two bits
inline constexpr std::size_t TEXTS = 10;    // strings
inline constexpr std::size_t TEXT_BYTES = 8;
inline constexpr std::size_t TEXT_REGISTERS = TEXT_BYTES / 2;
inline constexpr std::size_t INPUT = 40;  // int16, input registers
inline constexpr std::size_t FLOAT_BASE = HOLDING;
inline constexpr std::size_t WORD_BASE = FLOAT_BASE + 2 * FLOATS;
inline constexpr std::size_t TEXT_BASE = WORD_BASE + WORDS;
inline constexpr std::size_t SETPOINT_BASE = TEXT_BASE + TEXTS * TEXT_REGISTERS;
// Devices with one point more, so that a channel has POINTS / CHANNELS.
inline constexpr std::size_t LARGER_DEVICES = 20;
inline constexpr std::size_t SETPOINTS = 27;  // on the larger devices

// The simulator's spaces (test protocol): input 2, holding 3.
inline constexpr std::string_view INPUT_SPACE = "2";
inline constexpr std::string_view HOLDING_SPACE = "3";

// The read-write registers of device `device` (0-based) of a channel.
constexpr std::size_t setpoints_of(std::size_t device) {
    return device < LARGER_DEVICES ? SETPOINTS : SETPOINTS - 1;
}

// Channel `channel` (0-based) is `c<channel + 1>`; its devices are
// `c<channel + 1>d<device + 1>`, at unit ids 1 to DEVICES.
inline std::string channel_name(std::size_t channel) {
    return "c" + std::to_string(channel + 1);
}
inline std::string device_name(std::size_t channel, std::size_t device) {
    return channel_name(channel) + "d" + std::to_string(device + 1);
}

// The output of channel `channel`: `out<channel + 1>`, on the first
// setpoint of its first device.
inline std::string output_name(std::size_t channel) {
    return "out" + std::to_string(channel + 1);
}

// The tags of the first `channels` channels, in the fixture's form: every
// point's tag `<device>.<point>` and every bit's `<device>.<bit>`, with
// the channel's system tags.
inline std::vector<ChannelTags> channels(std::size_t channels = CHANNELS) {
    std::vector<ChannelTags> all;
    all.reserve(channels);
    for (std::size_t channel = 0; channel < channels; ++channel) {
        ChannelTags tags{.name = channel_name(channel), .tags = {}};
        tags.tags.reserve(POINTS / CHANNELS);
        for (std::size_t device = 0; device < DEVICES; ++device) {
            const std::string name = device_name(channel, device) + ".";
            for (std::size_t point = 0; point < HOLDING; ++point) {
                tags.tags.push_back(name + "h" + std::to_string(point));
            }
            for (std::size_t point = 0; point < FLOATS; ++point) {
                tags.typed_tags.emplace_back(name + "f" + std::to_string(point),
                                             "float64");
            }
            for (std::size_t point = 0; point < WORDS; ++point) {
                const std::string word = "w" + std::to_string(point);
                tags.tags.push_back(name + word);
                tags.bool_tags.push_back(name + word + "a");
                tags.bool_tags.push_back(name + word + "b");
            }
            for (std::size_t point = 0; point < TEXTS; ++point) {
                tags.typed_tags.emplace_back(name + "t" + std::to_string(point),
                                             "string");
            }
            for (std::size_t point = 0; point < INPUT; ++point) {
                tags.tags.push_back(name + "i" + std::to_string(point));
            }
            for (std::size_t point = 0; point < setpoints_of(device); ++point) {
                tags.tags.push_back(name + "s" + std::to_string(point));
            }
        }
        all.push_back(std::move(tags));
    }
    return all;
}

// The mode tag of each output, for the requester (`with_requester`).
inline std::vector<std::pair<std::string, std::string>> output_tags(
    std::size_t channels = CHANNELS) {
    std::vector<std::pair<std::string, std::string>> tags;
    for (std::size_t channel = 0; channel < channels; ++channel) {
        tags.emplace_back(output_name(channel) + ".mode", "int64");
    }
    return tags;
}

// One device's points (CS 4.7), in the order of the tags above.
inline std::string device_points(std::size_t device) {
    std::string text;
    for (std::size_t point = 0; point < HOLDING; ++point) {
        text +=
            "          - { name: h" + std::to_string(point) +
            (point < RANGED ? ", range: [0, 1000], unit: kPa" : "") +
            ", address: { table: holding, register: " + std::to_string(point) +
            ", type: uint16 } }\n";
    }
    for (std::size_t point = 0; point < FLOATS; ++point) {
        text += "          - { name: f" + std::to_string(point) +
                ", scale: { gain: 0.1, offset: -5 }, address: { table: "
                "holding, register: " +
                std::to_string(FLOAT_BASE + 2 * point) +
                ", type: float32 } }\n";
    }
    for (std::size_t point = 0; point < WORDS; ++point) {
        const std::string word = "w" + std::to_string(point);
        text.append("          - { name: ").append(word);
        text.append(", bits: { 0: ").append(word).append("a, 3: { name: ");
        text.append(word).append(
            "b, invert: true } }, address: { table: holding, register: ");
        text.append(std::to_string(WORD_BASE + point))
            .append(", type: uint16 } }\n");
    }
    for (std::size_t point = 0; point < TEXTS; ++point) {
        text += "          - { name: t" + std::to_string(point) +
                ", poll_group: slow, address: { table: holding, register: " +
                std::to_string(TEXT_BASE + point * TEXT_REGISTERS) +
                ", type: string, length: " + std::to_string(TEXT_BYTES) +
                " } }\n";
    }
    for (std::size_t point = 0; point < INPUT; ++point) {
        text += "          - { name: i" + std::to_string(point) +
                ", poll_group: fast, address: { table: input, register: " +
                std::to_string(point) + ", type: int16 } }\n";
    }
    for (std::size_t point = 0; point < setpoints_of(device); ++point) {
        text += "          - { name: s" + std::to_string(point) +
                ", access: rw, storage: volatile, write_limits: { "
                "min_interval: 1s, max_per_day: 1000 }, poll_group: slow, "
                "address: { table: holding, register: " +
                std::to_string(SETPOINT_BASE + point) + ", type: uint16 } }\n";
    }
    return text;
}

// The configuration (CS 4) of the first `channels` channels, `normal`
// polled every `normal_period`: a reload that changes only that period is
// carried live (a timing row).
inline std::string yaml(std::string_view normal_period = "1s",
                        std::size_t channels = CHANNELS) {
    std::string text = "channels:\n";
    for (std::size_t channel = 0; channel < channels; ++channel) {
        text +=
            "  - protocol: modbus\n    file: drivers/modbus/c1.yaml\n"
            "    channel: { name: " +
            channel_name(channel) +
            ", type: tcp, poll_groups: { fast: { period: 200ms, "
            "priority: 3 }, normal: { period: " +
            std::string(normal_period) +
            ", priority: 2 }, slow: { period: 10s, priority: 1 } } }\n"
            "    devices:\n";
        for (std::size_t device = 0; device < DEVICES; ++device) {
            text += "      - name: " + device_name(channel, device) +
                    "\n        unit_id: " + std::to_string(device + 1) +
                    "\n        bit_order: lsb0\n        points:\n" +
                    device_points(device);
        }
    }
    text += "outputs:\n";
    for (std::size_t channel = 0; channel < channels; ++channel) {
        text += "  - { name: " + output_name(channel) +
                ", area: a, safe_state: { value: 0 }, kind: setpoint, "
                "target: " +
                device_name(channel, 0) +
                ".s0, no_feedback: true, sbo: true, limits: { min: 0, "
                "max: 1000 } }\n";
    }
    return text;
}

// The simulator arguments of one channel: its 30 units' holding and input
// registers mapped.
inline std::vector<std::string> sim_args() {
    std::vector<std::string> args;
    for (std::size_t device = 0; device < DEVICES; ++device) {
        const std::string unit = std::to_string(device + 1);
        const std::size_t last_holding =
            SETPOINT_BASE + setpoints_of(device) - 1;
        args.insert(args.end(), {"--map", unit, std::string(HOLDING_SPACE), "0",
                                 std::to_string(last_holding)});
        args.insert(args.end(), {"--map", unit, std::string(INPUT_SPACE), "0",
                                 std::to_string(INPUT - 1)});
    }
    return args;
}

}  // namespace scada::test::driver_it::reference

#endif  // SCADA_TESTS_INTEGRATION_REFERENCE_LOAD_H
