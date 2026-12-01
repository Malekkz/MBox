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

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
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

private:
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
        return true;
    }

    bool raw_type(NodeId address, TestPoint& binding, PointRules& rules) {
        const std::string_view name = text(address, "type");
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
void bind_device(Binder& binder, NodeId device_node, CompiledDevice& device) {
    binder.device(device_node, device);
    std::size_t point_index = 0;
    for (const NodeId point_node : binder.items(device_node, "points")) {
        if (point_index >= device.points.size()) {
            binder.refuse(point_node, "more points than compiled");
            return;
        }
        binder.point(point_node, device.points[point_index++]);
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
            bind_device(binder, device_node, channel.devices[device_index++]);
        }
    }
    if (!binder.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "an address is refused"};
    }
    return {};
}

}  // namespace scada::driver::test
