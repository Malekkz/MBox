// The test protocol's `configure` (driver interface contract 2.2, 17;
// D-185): a subset of the Modbus addresses of configuration schemas Annex
// A, so that the compile step is tested on the trees of the conformance
// corpus without the Modbus driver.
//
// A channel's `type` gives its transport; a device's `unit_id` its unit; a
// point's `address` `{ table, register, type }` or `{ table, register, bit }`
// its space (coil 0, discrete 1, input 2, holding 3), its first unit, its
// unit count (16 bits each) and its raw kind and width; an address of
// encodings only (`write: { on, off }`), or the bits of a double point
// (`{ on, off }`), the register of `on`. The frames stay
// the test protocol's: it reads every point as an unsigned value of its units,
// so a decode is right for the unsigned and bit kinds only. A `string`
// address with a `length` binds a raw STRING of whole registers. Anything else
// in an address is refused with CF-650, the first protocol code.

#include "test_protocol.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::driver::test {

namespace {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;

constexpr std::uint16_t CF_ADDRESS = 650;
constexpr std::uint8_t UNIT_BITS = 16;
constexpr std::int64_t MAX_REGISTER = 65'535;
constexpr std::int64_t MAX_UNIT_ID = 255;
constexpr std::int64_t MAX_STRING_BYTES = 15;

struct TableName {
    std::string_view name;
    std::uint8_t space;
};
constexpr std::array<TableName, 4> TABLES{
    {{"coil", 0}, {"discrete", 1}, {"input", 2}, {"holding", 3}}};

struct RawType {
    std::string_view name;
    RawKind kind;
    std::uint8_t width;
};
constexpr std::array<RawType, 10> RAW_TYPES{{
    {"bool", RawKind::BOOL, 1},
    {"int16", RawKind::SIGNED, 16},
    {"uint16", RawKind::UNSIGNED, 16},
    {"int32", RawKind::SIGNED, 32},
    {"uint32", RawKind::UNSIGNED, 32},
    {"float32", RawKind::FLOAT, 32},
    {"int64", RawKind::SIGNED, 64},
    {"uint64", RawKind::UNSIGNED, 64},
    {"float64", RawKind::FLOAT, 64},
    // A.2's `epoch` of 32 bits, decoded to a time (its `width` and
    // `resolution` are not read here).
    {"epoch", RawKind::TIME, 32},
}};

class Binder {
public:
    Binder(const Document& document, const conf::ExpandedTree* tree,
           ConfigErrors& errors)
        : document_(&document), tree_(tree), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    [[nodiscard]] std::span<const NodeId> items(NodeId map,
                                                std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SEQUENCE) {
            return {};
        }
        return document_->items(*node);
    }

    [[nodiscard]] std::string_view text(NodeId map,
                                        std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SCALAR) {
            return {};
        }
        return document_->text(*node);
    }

    // At the device instance, as validation places it, when the tree is
    // given; else at the node.
    void refuse(NodeId node, const std::string& message) {
        ok_ = false;
        if (tree_ != nullptr) {
            errors_->add(
                conf::expanded_diagnostic(*tree_, CF_ADDRESS, node, message));
        } else {
            errors_->error(CF_ADDRESS, document_->location(node), message);
        }
    }

    static void channel(std::string_view type, CompiledChannel& out) {
        out.transport = TransportKind::TCP;
        if (type == "rtu") {
            out.transport = TransportKind::SERIAL;
        } else if (type == "rtu_over_tcp") {
            out.transport = TransportKind::RTU_OVER_TCP;
        }
    }

    void device(NodeId node, CompiledDevice& out) {
        auto binding = std::make_unique<TestDevice>();
        if (const std::optional<NodeId> unit = child(node, "unit_id")) {
            const Result<std::int64_t> read = conf::to_int64(*document_, *unit);
            if (!read.ok() || read.value() < 0 || read.value() > MAX_UNIT_ID) {
                refuse(*unit, "unit_id is not 0 to 255");
            } else {
                binding->unit_id = static_cast<std::uint8_t>(read.value());
            }
        }
        out.unit = binding->unit_id;
        out.read_rules.max_units = MAX_UNITS;
        out.protocol = std::move(binding);
    }

    void point(NodeId node, CompiledPoint& out) {
        const std::optional<NodeId> address = child(node, "address");
        if (!address) {
            refuse(node, "point " + out.name + " has no address");
            return;
        }
        auto binding = std::make_unique<TestPoint>();
        // A `wo` point whose address gives only its encodings
        // (`write: { on, off }`, A.5) is bound to the register of `on`; its
        // write lists come with the outputs.
        NodeId place = *address;
        if (!child(*address, "table")) {
            if (const std::optional<NodeId> write = child(*address, "write")) {
                place = child(*write, "on").value_or(*write);
            } else if (const std::optional<NodeId> on_bit =
                           child(*address, "on")) {
                // A double point of two or three bits (A.2): bound to the
                // register of `on`.
                place = *on_bit;
            }
        }
        if (!table(place, *binding) || !first(place, *binding)) {
            return;
        }
        if (place != *address) {
            out.rules.raw_kind = RawKind::UNSIGNED;
            out.rules.raw_width = UNIT_BITS;
        } else if (const std::optional<NodeId> bit = child(*address, "bit")) {
            if (!bit_of(*bit, *binding)) {
                return;
            }
            out.rules.raw_kind = RawKind::BOOL;
            out.rules.raw_width = 1;
        } else if (binding->space <= 1) {
            out.rules.raw_kind = RawKind::BOOL;
            out.rules.raw_width = 1;
        } else if (!raw_type(*address, *binding, out.rules)) {
            return;
        }
        out.protocol = std::move(binding);
    }

    // The lists of writes of `output` (D-180) from its target's address
    // (A.5): its `on` and `off` encodings, its `values`, a fixed `value`,
    // or else the converted value at the point's own units, which a bit
    // of a register cannot take alone (8.4). `write.type` gives the raw
    // type written when it differs from the type read (the output's
    // `write_type`), and the converted value is then written in its width.
    void writes(NodeId point_node, const CompiledPoint& point,
                std::uint32_t unit, CompiledOutput& output) {
        const auto* bound =
            dynamic_cast<const TestPoint*>(point.protocol.get());
        const std::optional<NodeId> address = child(point_node, "address");
        if (bound == nullptr || !address) {
            return;
        }
        const std::optional<NodeId> write = child(*address, "write");
        if (!write) {
            if (!bound->bit) {
                output.value = one_step(*bound, unit, 0, false);
            }
            return;
        }
        if (const std::optional<NodeId> steps = child(*write, "steps")) {
            several_steps(*steps, *bound, unit, output);
            return;
        }
        if (child(*write, "type") &&
            !write_type(*write, *bound, unit, output)) {
            return;
        }
        if (const std::optional<NodeId> on_side = child(*write, "on")) {
            output.on = fixed_at(*on_side, unit);
            if (const std::optional<NodeId> off = child(*write, "off")) {
                output.off = fixed_at(*off, unit);
            }
        } else if (const std::optional<NodeId> fixed = child(*write, "value")) {
            output.on = one_step(*bound, unit, pattern(*fixed), true);
        } else if (const std::optional<NodeId> values =
                       child(*write, "values")) {
            for (const conf::Entry& entry : document_->entries(*values)) {
                const std::string_view key = document_->text(entry.key);
                const bool is_on = key == "true" || key == "2";
                (is_on ? output.on : output.off) =
                    one_step(*bound, unit, pattern(entry.value), true);
            }
        }
    }

private:
    // `write.type`: the raw type written (A.5), and the value written in
    // its width, over as many registers as it takes.
    bool write_type(NodeId write, const TestPoint& bound, std::uint32_t unit,
                    CompiledOutput& output) {
        const std::string_view name = text(write, "type");
        for (const RawType& type : RAW_TYPES) {
            if (type.name == name && type.kind != RawKind::BOOL &&
                bound.space > 1 && !bound.bit) {
                output.write_type =
                    WriteType{.kind = type.kind, .width = type.width};
                TestPoint wide;
                wide.space = bound.space;
                wide.first = bound.first;
                wide.count = static_cast<std::uint8_t>(type.width / UNIT_BITS);
                output.value = one_step(wide, unit, 0, false);
                return true;
            }
        }
        refuse(write, "the test protocol writes no raw type \"" +
                          std::string(name) + "\" here");
        return false;
    }

    // `write: { steps: N }`, the test protocol's own: the order's value
    // written N times at the point's units, a list of N steps (1 to
    // WRITE_STEPS_MAX), for the stop budget's lists of several writes
    // (D-286).
    void several_steps(NodeId steps, const TestPoint& bound, std::uint32_t unit,
                       CompiledOutput& output) {
        const Result<std::uint64_t> read = conf::to_uint64(*document_, steps);
        if (!read.ok() || read.value() < 1 || read.value() > WRITE_STEPS_MAX) {
            refuse(steps, "steps is 1 to the most steps of a list");
            return;
        }
        WriteList list = one_step(bound, unit, 0, false);
        for (std::size_t step = 1; step < read.value(); ++step) {
            list.steps.at(step) = list.steps[0];
        }
        list.size = static_cast<std::uint8_t>(read.value());
        output.value = list;
    }

    // A list of one write at `place`: the order's value, or `fixed` as it
    // stands, in the units' width (a coil one bit, a register 16).
    static WriteList one_step(const TestPoint& place, std::uint32_t unit,
                              std::uint64_t fixed, bool is_fixed) {
        WriteList list;
        list.steps[0] =
            WriteStep{.space = place.space,
                      .unit_id = unit,
                      .first = place.first,
                      .count = place.count,
                      .carries = is_fixed ? WriteStep::Carries::FIXED
                                          : WriteStep::Carries::VALUE,
                      .pattern = fixed,
                      .width = static_cast<std::uint8_t>(
                          place.space < 2 ? 1 : UNIT_BITS * place.count)};
        list.size = 1;
        return list;
    }

    // `{ table, register, value }` of an `on` or `off` encoding.
    WriteList fixed_at(NodeId encoding, std::uint32_t unit) {
        TestPoint place;
        const std::optional<NodeId> value = child(encoding, "value");
        if (!table(encoding, place) || !first(encoding, place) || !value) {
            refuse(encoding, "an encoding is { table, register, value }");
            return {};
        }
        return one_step(place, unit, pattern(*value), true);
    }

    std::uint64_t pattern(NodeId node) {
        const Result<std::uint64_t> read = conf::to_uint64(*document_, node);
        if (!read.ok()) {
            refuse(node, "a write pattern is not a whole number");
            return 0;
        }
        return read.value();
    }

    bool table(NodeId address, TestPoint& out) {
        const std::string_view name = text(address, "table");
        for (const TableName& table : TABLES) {
            if (table.name == name) {
                out.space = table.space;
                return true;
            }
        }
        refuse(address,
               "the test protocol has no table \"" + std::string(name) + "\"");
        return false;
    }

    bool first(NodeId address, TestPoint& out) {
        std::optional<NodeId> node = child(address, "register");
        if (!node) {
            // `parts` (A.2): the register of the first, most significant.
            const std::optional<NodeId> parts = child(address, "parts");
            if (parts && document_->kind(*parts) == NodeKind::SEQUENCE &&
                !document_->items(*parts).empty()) {
                node = child(document_->items(*parts).front(), "register");
            }
        }
        if (!node) {
            refuse(address, "the address has no register");
            return false;
        }
        const Result<std::int64_t> read = conf::to_int64(*document_, *node);
        if (!read.ok() || read.value() < 0 || read.value() > MAX_REGISTER) {
            refuse(*node, "register is not 0 to 65535");
            return false;
        }
        out.first = static_cast<std::uint32_t>(read.value());
        return true;
    }

    bool bit_of(NodeId node, TestPoint& out) {
        const Result<std::int64_t> read = conf::to_int64(*document_, node);
        if (!read.ok() || read.value() < 0 || read.value() >= UNIT_BITS) {
            refuse(node, "bit is not 0 to 15");
            return false;
        }
        out.bit = true;
        out.bit_index = static_cast<std::uint8_t>(read.value());
        return true;
    }

    // The raw type of a register address: `type`, `uint16` when the
    // address gives none (CS A.1).
    bool raw_type(NodeId address, TestPoint& binding, PointRules& rules) {
        const std::string_view name =
            child(address, "type") ? text(address, "type") : "uint16";
        if (name == "string") {
            return string_type(address, binding, rules);
        }
        for (const RawType& type : RAW_TYPES) {
            if (type.name == name && type.kind != RawKind::BOOL) {
                rules.raw_kind = type.kind;
                rules.raw_width = type.width;
                binding.count =
                    static_cast<std::uint8_t>(type.width / UNIT_BITS);
                return true;
            }
        }
        refuse(address, "the test protocol has no raw type \"" +
                            std::string(name) + "\"");
        return false;
    }

    // `type: string` with `length` in bytes (A.3), two to a register: a
    // raw STRING of whole registers, so that the framework's checks of a
    // string word are reachable. Up to 15 bytes, so that the width in bits
    // fits its byte.
    bool string_type(NodeId address, TestPoint& binding, PointRules& rules) {
        const std::optional<NodeId> length = child(address, "length");
        if (!length) {
            refuse(address, "a string needs a length");
            return false;
        }
        const Result<std::int64_t> read = conf::to_int64(*document_, *length);
        if (!read.ok() || read.value() < 1 || read.value() > MAX_STRING_BYTES) {
            refuse(*length, "a string's length is not 1 to 15");
            return false;
        }
        binding.count = static_cast<std::uint8_t>((read.value() + 1) / 2);
        if (child(address, "encoding")) {
            const std::string_view encoding = text(address, "encoding");
            if (encoding == "latin1") {
                // Converted to UTF-8 in the text buffer (DI 2.2).
                binding.text = TextForm::LATIN1;
            } else if (encoding != "ascii" && encoding != "utf8") {
                refuse(address, "the test protocol has no encoding \"" +
                                    std::string(encoding) + "\"");
                return false;
            }
        }
        rules.raw_kind = RawKind::STRING;
        rules.raw_width = static_cast<std::uint8_t>(binding.count * UNIT_BITS);
        return true;
    }

    const Document* document_;
    const conf::ExpandedTree* tree_;
    ConfigErrors* errors_;
    bool ok_ = true;
};

// One device: its unit, its points in the order of the file, then one
// point per identity check that reads an address (D-147).
// Holds every output of `device` whose target's first register is at
// least `first` (D-258).
void hold_outputs_from(std::uint32_t first, CompiledDevice& device) {
    for (CompiledOutput& output : device.outputs) {
        const auto* bound =
            output.point < device.points.size()
                ? dynamic_cast<const TestPoint*>(
                      device.points[output.point].protocol.get())
                : nullptr;
        if (bound != nullptr && bound->first >= first) {
            output.held = HELD_REASON;
        }
    }
}

void bind_device(Binder& binder, NodeId device_node, CompiledDevice& device) {
    binder.device(device_node, device);
    std::size_t point_index = 0;
    const std::span<const NodeId> points = binder.items(device_node, "points");
    for (const NodeId point_node : points) {
        if (point_index >= device.points.size()) {
            binder.refuse(point_node, "more points than compiled");
            return;
        }
        binder.point(point_node, device.points[point_index++]);
    }
    // A `latin1` string's UTF-8 takes up to two bytes a byte: the device
    // declares a decoded-text bound of twice its frame (DI 2.2, 2.8).
    const bool converts =
        std::ranges::any_of(device.points, [](const CompiledPoint& point) {
            const auto* bound =
                dynamic_cast<const TestPoint*>(point.protocol.get());
            return bound != nullptr && bound->text == TextForm::LATIN1;
        });
    if (auto* unit = dynamic_cast<TestDevice*>(device.protocol.get());
        converts && unit != nullptr) {
        unit->text_bound = 2 * (ANSWER_HEADER_BYTES + (2 * MAX_UNITS));
    }
    // The outputs the framework placed on the file's points (D-185).
    for (CompiledOutput& output : device.outputs) {
        if (output.point < points.size()) {
            binder.writes(points[output.point], device.points[output.point],
                          device.unit, output);
        }
    }
    for (const NodeId check : binder.items(device_node, "identify")) {
        if (binder.child(check, "address") &&
            point_index < device.points.size()) {
            binder.point(check, device.points[point_index++]);
        }
    }
}

}  // namespace

Status TestProtocol::configure(const DriverConfig& config, CompiledConfig& out,
                               ConfigErrors& errors) const noexcept {
    try {
        return configure_throwing(config, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED,
                "out of memory while configuring"};
    }
}

Status TestProtocol::configure_throwing(const DriverConfig& config,
                                        CompiledConfig& out,
                                        ConfigErrors& errors) const {
    const Document& document = *config.document;
    Binder binder(document, config.tree, errors);
    const std::optional<NodeId> channels =
        binder.child(config.root, "channels");
    if (!channels) {
        return {};
    }
    std::size_t channel_index = 0;
    for (const NodeId item : document.items(*channels)) {
        if (channel_index >= out.channels.size()) {
            binder.refuse(item, "the file has more channels than compiled");
            break;
        }
        CompiledChannel& channel = out.channels[channel_index++];
        if (const std::optional<NodeId> keys = binder.child(item, "channel")) {
            Binder::channel(binder.text(*keys, "type"), channel);
        }
        if (not_run_rtu_ && channel.transport != TransportKind::TCP) {
            channel.not_run = "rtu framing is not in this build";
        }
        const std::optional<NodeId> devices = binder.child(item, "devices");
        if (!devices) {
            continue;
        }
        std::size_t device_index = 0;
        for (const NodeId device_node : document.items(*devices)) {
            if (device_index >= channel.devices.size()) {
                binder.refuse(device_node, "more devices than compiled");
                break;
            }
            CompiledDevice& device = channel.devices[device_index++];
            bind_device(binder, device_node, device);
            if (held_from_) {
                hold_outputs_from(*held_from_, device);
            }
            if (faults_.configure_unit == device.unit) {
                allocate_what_no_system_grants();
            }
        }
    }
    if (!binder.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "an address is refused"};
    }
    return {};
}

}  // namespace scada::driver::test
