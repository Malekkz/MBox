// The Modbus protocol's `configure` (driver interface contract 2.2, 17;
// configuration schemas contract annex A; decision D-242): the keys of A.1
// to A.4 of every channel, device and point, bound into the protocol data
// of binding.h. A second line behind validation (CS 13.1): validation
// refuses the same trees first wherever it can, so a refusal here means the
// two disagree, and the check mode reports it at validation.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/timing.h"
#include "scada/drv_modbus/binding.h"
#include "scada/drv_modbus/frame.h"
#include "scada/drv_modbus/protocol.h"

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

namespace scada::drv_modbus {

namespace {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;
using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledPoint;
using driver::RawKind;
using driver::ReadRange;

// The codes of CS A.6, and the framework's second-line codes of DI 17.1
// that a protocol's `configure` gives too.
constexpr std::uint16_t CF_VALUE = 641;
constexpr std::uint16_t CF_MISSING = 642;
constexpr std::uint16_t CF_PLAN = 650;
constexpr std::uint16_t CF_FUNCTION = 651;
constexpr std::uint16_t CF_SIDE_EFFECT_READ = 653;

constexpr std::int64_t MAX_ADDRESS = 65'535;
constexpr std::int64_t MAX_UNIT_ID = 255;
constexpr std::int64_t RTU_MIN_UNIT_ID = 1;
constexpr std::int64_t RTU_MAX_UNIT_ID = 247;
constexpr std::int64_t DEFAULT_PORT = 502;
constexpr std::int64_t MAX_PORT = 65'535;
constexpr std::int64_t DEFAULT_BAUD = 19'200;
constexpr std::int64_t MIN_BAUD = 300;
constexpr std::int64_t MAX_BAUD = 4'000'000;
constexpr std::int64_t RTU_DATA_BITS = 8;
constexpr std::int64_t MAX_TURNAROUND_NS = 1'000'000'000;
constexpr std::int64_t MAX_GAP = 124;
constexpr std::int64_t MAX_WRITE_REGISTERS = 123;
constexpr unsigned REGISTER_BITS = 16;
constexpr std::uint32_t ALL_FUNCTIONS = (1U << 1U) | (1U << 2U) | (1U << 3U) |
                                        (1U << 4U) | (1U << 5U) | (1U << 6U) |
                                        (1U << 15U) | (1U << 16U);

struct Named {
    std::string_view name;
    std::uint8_t value;
};

constexpr std::array<Named, 4> TABLE_NAMES{{
    {"coil", static_cast<std::uint8_t>(Table::COIL)},
    {"discrete", static_cast<std::uint8_t>(Table::DISCRETE)},
    {"input", static_cast<std::uint8_t>(Table::INPUT)},
    {"holding", static_cast<std::uint8_t>(Table::HOLDING)},
}};

struct TypeInfo {
    std::string_view name;
    RawType type;
    RawKind kind;
    std::uint8_t width;       // bits of the raw value
    std::uint16_t registers;  // registers it takes
};

constexpr std::array<TypeInfo, 11> TYPES{{
    {"bool", RawType::BOOL, RawKind::BOOL, 16, 1},
    {"int8", RawType::INT8, RawKind::SIGNED, 8, 1},
    {"uint8", RawType::UINT8, RawKind::UNSIGNED, 8, 1},
    {"int16", RawType::INT16, RawKind::SIGNED, 16, 1},
    {"uint16", RawType::UINT16, RawKind::UNSIGNED, 16, 1},
    {"int32", RawType::INT32, RawKind::SIGNED, 32, 2},
    {"uint32", RawType::UINT32, RawKind::UNSIGNED, 32, 2},
    {"int64", RawType::INT64, RawKind::SIGNED, 64, 4},
    {"uint64", RawType::UINT64, RawKind::UNSIGNED, 64, 4},
    {"float32", RawType::FLOAT32, RawKind::FLOAT, 32, 2},
    {"float64", RawType::FLOAT64, RawKind::FLOAT, 64, 4},
}};

// The raw types and address keys of slice 105b-2 (CS A.2): refused here
// until that slice binds them.
constexpr std::array<std::string_view, 5> LATER_TYPES{
    "string", "bytes", "mod10k", "epoch", "datetime"};

// The read function of a table (CS A.2: 1, 2, 4, 3).
constexpr std::uint8_t read_function(Table table) noexcept {
    switch (table) {
        case Table::COIL:
            return static_cast<std::uint8_t>(Function::READ_COILS);
        case Table::DISCRETE:
            return static_cast<std::uint8_t>(Function::READ_DISCRETE_INPUTS);
        case Table::INPUT:
            return static_cast<std::uint8_t>(Function::READ_INPUT_REGISTERS);
        case Table::HOLDING:
            break;
    }
    return static_cast<std::uint8_t>(Function::READ_HOLDING_REGISTERS);
}

std::string table_name(Table table) {
    return std::string(TABLE_NAMES.at(static_cast<std::size_t>(table)).name);
}

class Binder {
public:
    Binder(const Document& document, const conf::ExpandedTree* tree,
           driver::ConfigErrors& errors)
        : document_(&document), tree_(tree), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const Document& document() const noexcept {
        return *document_;
    }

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

    // At the device instance, as validation places it, when the tree is
    // given; else at the node.
    void refuse(std::uint16_t code, NodeId node, std::string message) {
        ok_ = false;
        if (tree_ != nullptr) {
            errors_->add(conf::expanded_diagnostic(*tree_, code, node,
                                                   std::move(message)));
        } else {
            errors_->error(code, document_->location(node), message);
        }
    }

    void not_allowed(NodeId node, std::string_view key) {
        refuse(CF_VALUE, node,
               std::string(key) + ": " + scalar_text(node) + " is not allowed");
    }

    void missing(NodeId node, std::string_view key) {
        refuse(CF_MISSING, node, std::string(key) + " is missing");
    }

    // The integer at `key` of `map`, within [lowest, highest]; `fallback` when
    // the key is absent; nothing (refused) when it is out of range.
    std::optional<std::int64_t> integer(NodeId map, std::string_view key,
                                        std::int64_t lowest,
                                        std::int64_t highest,
                                        std::optional<std::int64_t> fallback) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        return integer_at(*node, key, lowest, highest);
    }

    std::optional<std::int64_t> integer_at(NodeId node, std::string_view key,
                                           std::int64_t lowest,
                                           std::int64_t highest) {
        const Result<std::int64_t> read = conf::to_int64(*document_, node);
        if (!read.ok() || read.value() < lowest || read.value() > highest) {
            not_allowed(node, key);
            return std::nullopt;
        }
        return read.value();
    }

    // The word at `key` of `map` among `names`; `fallback` when absent;
    // nothing (refused) when it is none of them.
    template <std::size_t N>
    std::optional<std::uint8_t> word(NodeId map, std::string_view key,
                                     const std::array<Named, N>& names,
                                     std::optional<std::uint8_t> fallback) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        const std::string_view text = scalar(*node);
        for (const Named& each : names) {
            if (each.name == text) {
                return each.value;
            }
        }
        not_allowed(*node, key);
        return std::nullopt;
    }

    std::optional<bool> boolean(NodeId map, std::string_view key,
                                bool fallback) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        const Result<bool> read = conf::to_bool(*document_, *node);
        if (!read.ok()) {
            not_allowed(*node, key);
            return std::nullopt;
        }
        return read.value();
    }

    [[nodiscard]] std::string_view scalar(NodeId node) const {
        return document_->kind(node) == NodeKind::SCALAR ? document_->text(node)
                                                         : std::string_view();
    }

    [[nodiscard]] std::string scalar_text(NodeId node) const {
        return document_->kind(node) == NodeKind::SCALAR
                   ? std::string(document_->text(node))
                   : std::string("a collection");
    }

private:
    const Document* document_;
    const conf::ExpandedTree* tree_;
    driver::ConfigErrors* errors_;
    bool ok_ = true;
};

// --- Channels ------------------------------------------------------------

constexpr std::array<Named, 3> CHANNEL_TYPES{{
    {"tcp", static_cast<std::uint8_t>(ChannelType::TCP)},
    {"rtu", static_cast<std::uint8_t>(ChannelType::RTU)},
    {"rtu_over_tcp", static_cast<std::uint8_t>(ChannelType::RTU_OVER_TCP)},
}};

constexpr std::array<Named, 3> PARITIES{{
    {"none", static_cast<std::uint8_t>(LineParity::NONE)},
    {"even", static_cast<std::uint8_t>(LineParity::EVEN)},
    {"odd", static_cast<std::uint8_t>(LineParity::ODD)},
}};

void bind_serial(Binder& binder, NodeId keys, ModbusChannel& binding,
                 CompiledChannel& out) {
    if (const std::optional<NodeId> path = binder.child(keys, "device")) {
        binding.device = std::string(binder.scalar(*path));
    } else {
        binder.missing(keys, "device");
    }
    binding.baud = static_cast<std::uint32_t>(
        binder.integer(keys, "baud", MIN_BAUD, MAX_BAUD, DEFAULT_BAUD)
            .value_or(DEFAULT_BAUD));
    binding.data_bits =
        static_cast<std::uint8_t>(binder
                                      .integer(keys, "data_bits", RTU_DATA_BITS,
                                               RTU_DATA_BITS, RTU_DATA_BITS)
                                      .value_or(RTU_DATA_BITS));
    binding.parity = static_cast<LineParity>(
        binder
            .word(keys, "parity", PARITIES,
                  static_cast<std::uint8_t>(LineParity::EVEN))
            .value_or(static_cast<std::uint8_t>(LineParity::EVEN)));
    binding.stop_bits = static_cast<std::uint8_t>(
        binder.integer(keys, "stop_bits", 1, 2, 1).value_or(1));
    std::int64_t turnaround_ns = 0;
    if (const std::optional<NodeId> node = binder.child(keys, "turnaround")) {
        const Result<std::int64_t> read =
            conf::to_duration_ns(binder.document(), *node);
        if (!read.ok() || read.value() < 0 ||
            read.value() > MAX_TURNAROUND_NS) {
            binder.not_allowed(*node, "turnaround");
        } else {
            turnaround_ns = read.value();
        }
    }
    out.line = driver::LineTiming{
        .bit_rate = binding.baud,
        .bits_per_char = driver::bits_per_char(
            binding.data_bits, binding.parity != LineParity::NONE,
            binding.stop_bits),
        .turnaround_ns = turnaround_ns};
}

void bind_channel(Binder& binder, NodeId item, CompiledChannel& out) {
    auto binding = std::make_unique<ModbusChannel>();
    const std::optional<NodeId> keys = binder.child(item, "channel");
    if (!keys) {
        binder.missing(item, "channel");
        out.protocol = std::move(binding);
        return;
    }
    if (!binder.child(*keys, "type")) {
        binder.missing(*keys, "type");
    } else if (const std::optional<std::uint8_t> type =
                   binder.word(*keys, "type", CHANNEL_TYPES, std::nullopt)) {
        binding->type = static_cast<ChannelType>(*type);
    }
    switch (binding->type) {
        case ChannelType::TCP:
            out.transport = driver::TransportKind::TCP;
            break;
        case ChannelType::RTU_OVER_TCP:
            out.transport = driver::TransportKind::RTU_OVER_TCP;
            break;
        case ChannelType::RTU:
            out.transport = driver::TransportKind::SERIAL;
            break;
    }
    if (binding->type == ChannelType::RTU) {
        bind_serial(binder, *keys, *binding, out);
    } else {
        if (const std::optional<NodeId> host = binder.child(*keys, "host")) {
            binding->host = std::string(binder.scalar(*host));
            if (binding->host.empty()) {
                binder.not_allowed(*host, "host");
            }
        } else {
            binder.missing(*keys, "host");
        }
        binding->port = static_cast<std::uint16_t>(
            binder.integer(*keys, "port", 1, MAX_PORT, DEFAULT_PORT)
                .value_or(DEFAULT_PORT));
    }
    out.protocol = std::move(binding);
}

// --- Devices -------------------------------------------------------------

constexpr std::array<Named, 3> GAP_POLICIES{{
    {"illegal", static_cast<std::uint8_t>(GapPolicy::ILLEGAL)},
    {"reads_zero", static_cast<std::uint8_t>(GapPolicy::READS_ZERO)},
    {"reads_sentinel", static_cast<std::uint8_t>(GapPolicy::READS_SENTINEL)},
}};

constexpr std::array<Named, 2> BIT_ORDERS{{
    {"lsb0", static_cast<std::uint8_t>(BitOrder::LSB0)},
    {"msb0", static_cast<std::uint8_t>(BitOrder::MSB0)},
}};

constexpr std::array<Named, 4> RANGE_KINDS{{
    {"no_read", static_cast<std::uint8_t>(ReadRange::Kind::NO_READ)},
    {"atomic", static_cast<std::uint8_t>(ReadRange::Kind::ATOMIC)},
    {"exclusive", static_cast<std::uint8_t>(ReadRange::Kind::EXCLUSIVE)},
    {"side_effect", static_cast<std::uint8_t>(ReadRange::Kind::SIDE_EFFECT)},
}};

// A range's text in a message: `holding 10 to 13 of unit 1`.
std::string range_text(const ReadRange& range) {
    return table_name(static_cast<Table>(range.space)) + " " +
           std::to_string(range.first) + " to " + std::to_string(range.last) +
           " of unit " + std::to_string(range.unit_id);
}

// The device's address of a register as written: `register` minus
// `address_base` (CS A.1), within the table.
std::optional<std::uint16_t> address_of(Binder& binder, NodeId node,
                                        std::string_view key,
                                        std::uint8_t base) {
    const std::optional<std::int64_t> written =
        binder.integer_at(node, key, base, MAX_ADDRESS + base);
    if (!written) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(*written - base);
}

std::uint32_t bind_functions(Binder& binder, NodeId device) {
    const std::optional<NodeId> node = binder.child(device, "functions");
    if (!node) {
        return ALL_FUNCTIONS;
    }
    std::uint32_t functions = 0;
    for (const NodeId item : binder.items(device, "functions")) {
        const std::optional<std::int64_t> function =
            binder.integer_at(item, "functions", 1, REGISTER_BITS);
        if (!function) {
            continue;
        }
        const std::uint32_t bit = 1U << static_cast<unsigned>(*function);
        if ((ALL_FUNCTIONS & bit) == 0) {
            binder.not_allowed(item, "functions");
            continue;
        }
        functions |= bit;
    }
    return functions;
}

void bind_ranges(Binder& binder, NodeId read, const ModbusDevice& device,
                 std::uint8_t base, driver::ReadRules& rules) {
    for (const NodeId item : binder.items(read, "ranges")) {
        const std::optional<std::uint8_t> kind =
            binder.word(item, "kind", RANGE_KINDS, std::nullopt);
        const std::optional<std::uint8_t> table =
            binder.word(item, "table", TABLE_NAMES, std::nullopt);
        const std::optional<NodeId> first_node = binder.child(item, "first");
        const std::optional<NodeId> last_node = binder.child(item, "last");
        for (const std::string_view key : {"kind", "table", "first", "last"}) {
            if (!binder.child(item, key)) {
                binder.missing(item, key);
            }
        }
        if (!kind || !table || !first_node || !last_node) {
            continue;
        }
        const std::optional<std::uint16_t> first =
            address_of(binder, *first_node, "first", base);
        const std::optional<std::uint16_t> last =
            address_of(binder, *last_node, "last", base);
        const std::optional<std::int64_t> unit = binder.integer(
            item, "unit_id", 0, MAX_UNIT_ID, std::int64_t{device.unit_id});
        if (!first || !last || !unit) {
            continue;
        }
        if (*last < *first) {
            binder.not_allowed(*last_node, "last");
            continue;
        }
        const ReadRange range{.kind = static_cast<ReadRange::Kind>(*kind),
                              .space = *table,
                              .unit_id = static_cast<std::uint32_t>(*unit),
                              .first = *first,
                              .last = *last};
        const std::uint64_t most = bit_table(static_cast<Table>(*table))
                                       ? device.max_bits
                                       : device.max_registers;
        if (range.kind == ReadRange::Kind::ATOMIC &&
            range.last - range.first + 1 > most) {
            binder.refuse(CF_PLAN, item,
                          "range " + range_text(range) +
                              " cannot be read in one request");
        }
        rules.ranges.push_back(range);
    }
}

// The device's keys (A.1, A.4) and its read rules.
std::unique_ptr<ModbusDevice> bind_device(Binder& binder, NodeId node,
                                          ChannelType channel,
                                          CompiledDevice& out) {
    auto binding = std::make_unique<ModbusDevice>();
    const bool rtu = channel == ChannelType::RTU;
    if (!binder.child(node, "unit_id")) {
        binder.missing(node, "unit_id");
    } else if (const std::optional<std::int64_t> unit = binder.integer(
                   node, "unit_id", rtu ? RTU_MIN_UNIT_ID : 0,
                   rtu ? RTU_MAX_UNIT_ID : MAX_UNIT_ID, std::nullopt)) {
        binding->unit_id = static_cast<std::uint8_t>(*unit);
    }
    out.unit = binding->unit_id;
    binding->functions = bind_functions(binder, node);
    binding->bit_order = static_cast<BitOrder>(
        binder.word(node, "bit_order", BIT_ORDERS, std::uint8_t{0})
            .value_or(0));
    const auto base = static_cast<std::uint8_t>(
        binder.integer(node, "address_base", 0, 1, 0).value_or(0));
    const std::optional<NodeId> read = binder.child(node, "read");
    const NodeId rules = read.value_or(node);
    const auto read_integer = [&](std::string_view key, std::int64_t lowest,
                                  std::int64_t highest, std::int64_t fallback) {
        if (!read) {
            return fallback;
        }
        return binder.integer(rules, key, lowest, highest, fallback)
            .value_or(fallback);
    };
    binding->max_registers = static_cast<std::uint16_t>(read_integer(
        "max_registers", 1, MAX_READ_REGISTERS, MAX_READ_REGISTERS));
    binding->max_bits = static_cast<std::uint16_t>(
        read_integer("max_bits", 1, MAX_READ_BITS, MAX_READ_BITS));
    binding->max_gap =
        static_cast<std::uint16_t>(read_integer("max_gap", 0, MAX_GAP, 0));
    binding->max_write_registers = static_cast<std::uint16_t>(read_integer(
        "max_write_registers", 1, MAX_WRITE_REGISTERS, MAX_WRITE_REGISTERS));
    if (read) {
        binding->gap_policy = static_cast<GapPolicy>(
            binder
                .word(rules, "gap_policy", GAP_POLICIES,
                      static_cast<std::uint8_t>(GapPolicy::ILLEGAL))
                .value_or(static_cast<std::uint8_t>(GapPolicy::ILLEGAL)));
        binding->input_as_holding =
            binder.boolean(rules, "input_as_holding", false).value_or(false);
    }
    // CS A.4: with `illegal`, no gap is bridged (CF-208).
    const std::uint16_t gap =
        binding->gap_policy == GapPolicy::ILLEGAL ? 0 : binding->max_gap;
    out.read_rules.max_units = binding->max_registers;
    out.read_rules.max_gap = 0;
    out.read_rules.spaces.clear();
    for (std::uint32_t table = 0; table < TABLES; ++table) {
        const bool bits = bit_table(static_cast<Table>(table));
        out.read_rules.spaces.push_back(driver::SpaceLimits{
            .space = table,
            .max_units = bits ? binding->max_bits : binding->max_registers,
            .max_gap = bits ? 0U : gap});
    }
    out.read_rules.ranges.clear();
    if (read) {
        bind_ranges(binder, rules, *binding, base, out.read_rules);
    }
    return binding;
}

// --- Points --------------------------------------------------------------

constexpr std::array<Named, 2> ORDERS{{
    {"big", static_cast<std::uint8_t>(Order::BIG)},
    {"little", static_cast<std::uint8_t>(Order::LITTLE)},
}};

constexpr std::array<Named, 2> BYTES{{
    {"high", static_cast<std::uint8_t>(Byte::HIGH)},
    {"low", static_cast<std::uint8_t>(Byte::LOW)},
}};

// What a point's binding needs of its device.
struct DeviceView {
    const ModbusDevice* binding;
    const CompiledDevice* device;
    std::uint8_t base;
};

class PointBinder {
public:
    PointBinder(Binder& binder, const DeviceView& view)
        : binder_(&binder), view_(view) {}

    // Binds `point` from the address at `node` (a point, or an identity
    // check's item). A `wo` point whose address is only its write
    // encodings has no read address.
    void bind(NodeId node, CompiledPoint& point) {
        auto binding = std::make_unique<ModbusPoint>();
        binding->unit_id = view_.binding->unit_id;
        const std::optional<NodeId> address = binder_->child(node, "address");
        if (!address) {
            binder_->missing(node, "address");
        } else if (!binder_->child(*address, "table") &&
                   point.access == driver::Access::WO &&
                   binder_->child(*address, "write")) {
            // An address of encodings only (CS A.5): the write path's.
        } else {
            bind_address(*address, point, *binding);
        }
        point.protocol = std::move(binding);
    }

private:
    void bind_address(NodeId address, CompiledPoint& point,
                      ModbusPoint& binding) {
        for (const std::string_view key :
             {"parts", "on", "off", "fault", "length", "encoding", "count",
              "width", "resolution", "fields", "device_time"}) {
            if (const std::optional<NodeId> later =
                    binder_->child(address, key)) {
                binder_->refuse(
                    CF_VALUE, *later,
                    std::string(key) + " is not bound by this driver yet");
                return;
            }
        }
        if (!binder_->child(address, "table")) {
            binder_->missing(address, "table");
            return;
        }
        const std::optional<std::uint8_t> table =
            binder_->word(address, "table", TABLE_NAMES, std::nullopt);
        if (!table) {
            return;
        }
        binding.table = static_cast<Table>(*table);
        const std::optional<NodeId> reg = binder_->child(address, "register");
        if (!reg) {
            binder_->missing(address, "register");
            return;
        }
        const std::optional<std::uint16_t> first =
            address_of(*binder_, *reg, "register", view_.base);
        const std::optional<std::int64_t> unit =
            binder_->integer(address, "unit_id", 0, MAX_UNIT_ID,
                             std::int64_t{view_.binding->unit_id});
        if (!first || !unit) {
            return;
        }
        binding.address = *first;
        binding.unit_id = static_cast<std::uint8_t>(*unit);
        binding.byte_order = static_cast<Order>(
            binder_
                ->word(address, "byte_order", ORDERS,
                       static_cast<std::uint8_t>(Order::BIG))
                .value_or(static_cast<std::uint8_t>(Order::BIG)));
        binding.word_order = static_cast<Order>(
            binder_
                ->word(address, "word_order", ORDERS,
                       static_cast<std::uint8_t>(Order::BIG))
                .value_or(static_cast<std::uint8_t>(Order::BIG)));
        if (bit_table(binding.table)) {
            bind_bit_table(address, point, binding);
        } else if (!bind_register(address, point, binding)) {
            return;
        }
        if (std::uint32_t{binding.address} + binding.count - 1 > MAX_ADDRESS) {
            binder_->not_allowed(*reg, "register");
            return;
        }
        check_read(address, point, binding);
    }

    void bind_bit_table(NodeId address, CompiledPoint& point,
                        ModbusPoint& binding) {
        for (const std::string_view key : {"bit", "field", "byte"}) {
            if (const std::optional<NodeId> node =
                    binder_->child(address, key)) {
                binder_->not_allowed(*node, key);
            }
        }
        if (const std::optional<NodeId> type = binder_->child(address, "type");
            type && binder_->scalar(*type) != "bool") {
            binder_->not_allowed(*type, "type");
        }
        binding.type = RawType::BOOL;
        binding.count = 1;
        point.rules.raw_kind = RawKind::BOOL;
        point.rules.raw_width = 1;
    }

    // A register value: its type, and a bit, a field or a byte of it.
    bool bind_register(NodeId address, CompiledPoint& point,
                       ModbusPoint& binding) {
        std::string_view name = "uint16";
        const std::optional<NodeId> type_node = binder_->child(address, "type");
        if (type_node) {
            name = binder_->scalar(*type_node);
        }
        if (std::find(LATER_TYPES.begin(), LATER_TYPES.end(), name) !=
            LATER_TYPES.end()) {
            binder_->refuse(CF_VALUE, *type_node,
                            "type " + std::string(name) +
                                " is not bound by this driver yet");
            return false;
        }
        const auto* info = std::find_if(
            TYPES.begin(), TYPES.end(),
            [&](const TypeInfo& each) { return each.name == name; });
        if (info == TYPES.end()) {
            binder_->not_allowed(type_node.value_or(address), "type");
            return false;
        }
        binding.type = info->type;
        binding.count = info->registers;
        point.rules.raw_kind = info->kind;
        point.rules.raw_width = info->width;
        const std::optional<NodeId> bit = binder_->child(address, "bit");
        const std::optional<NodeId> field = binder_->child(address, "field");
        const std::optional<NodeId> byte = binder_->child(address, "byte");
        const bool eight = info->width == 8;
        if (eight != byte.has_value()) {
            if (eight) {
                binder_->missing(address, "byte");
            } else {
                binder_->not_allowed(*byte, "byte");
            }
            return false;
        }
        if (byte) {
            binding.byte = static_cast<Byte>(
                binder_->word(address, "byte", BYTES, std::uint8_t{0})
                    .value_or(0));
        }
        if (bit && field) {
            binder_->not_allowed(*field, "field");
            return false;
        }
        if (bit) {
            return bind_bit(*bit, point, binding);
        }
        if (field) {
            return bind_field(*field, *info, point, binding);
        }
        bits_in_order(point);
        return true;
    }

    // `bit`: one bit of a register (CS A.2), a BOOL.
    bool bind_bit(NodeId node, CompiledPoint& point, ModbusPoint& binding) {
        if (binding.type == RawType::FLOAT32 ||
            binding.type == RawType::FLOAT64 || binding.count != 1 ||
            binding.byte != Byte::NONE) {
            binder_->not_allowed(node, "bit");
            return false;
        }
        const std::optional<std::int64_t> bit =
            binder_->integer_at(node, "bit", 0, REGISTER_BITS - 1);
        if (!bit || !has_bit_order(node)) {
            return false;
        }
        binding.bit = numbered(static_cast<std::uint8_t>(*bit), REGISTER_BITS);
        point.rules.raw_kind = RawKind::BOOL;
        point.rules.raw_width = 1;
        return true;
    }

    // `field: [lo, hi]`: bits of the value, shifted down; sign-extended
    // from `hi` for a signed type (CS A.2).
    bool bind_field(NodeId node, const TypeInfo& info, CompiledPoint& point,
                    ModbusPoint& binding) {
        const Document& document = binder_->document();
        if (info.kind == RawKind::FLOAT || info.kind == RawKind::BOOL ||
            document.kind(node) != NodeKind::SEQUENCE ||
            document.items(node).size() != 2) {
            binder_->not_allowed(node, "field");
            return false;
        }
        const std::optional<std::int64_t> low = binder_->integer_at(
            document.items(node)[0], "field", 0, info.width - 1);
        const std::optional<std::int64_t> high = binder_->integer_at(
            document.items(node)[1], "field", 0, info.width - 1);
        if (!low || !high || *high < *low || !has_bit_order(node)) {
            if (low && high && *high < *low) {
                binder_->not_allowed(node, "field");
            }
            return false;
        }
        const std::uint8_t first =
            numbered(static_cast<std::uint8_t>(*low), info.width);
        const std::uint8_t last =
            numbered(static_cast<std::uint8_t>(*high), info.width);
        binding.field_lo = std::min(first, last);
        binding.field_hi = std::max(first, last);
        point.rules.raw_width =
            static_cast<std::uint8_t>(binding.field_hi - binding.field_lo + 1);
        bits_in_order(point);
        return true;
    }

    bool has_bit_order(NodeId node) {
        if (view_.binding->bit_order == BitOrder::NONE) {
            binder_->missing(node, "bit_order");
            return false;
        }
        return true;
    }

    // Bit `bit` of a `width`-bit value, numbered from its least significant
    // bit as the framework numbers bits (BitRule).
    [[nodiscard]] std::uint8_t numbered(std::uint8_t bit,
                                        unsigned width) const noexcept {
        return view_.binding->bit_order == BitOrder::MSB0
                   ? static_cast<std::uint8_t>(width - 1 - bit)
                   : bit;
    }

    // The framework's `bits` (CS 5.4) are numbered as the device's
    // `bit_order` says; BitRule counts from the least significant bit.
    void bits_in_order(CompiledPoint& point) {
        if (point.rules.bits.empty() ||
            view_.binding->bit_order != BitOrder::MSB0) {
            return;
        }
        for (driver::BitRule& rule : point.rules.bits) {
            if (rule.bit < point.rules.raw_width) {
                rule.bit = numbered(rule.bit, point.rules.raw_width);
            }
        }
    }

    // The function the read needs (CF-651), and a value that one request
    // cannot hold (CF-650).
    void check_read(NodeId address, const CompiledPoint& point,
                    const ModbusPoint& binding) {
        if (point.access == driver::Access::WO) {
            return;
        }
        const std::uint32_t functions = view_.binding->functions;
        const std::uint8_t function = read_function(binding.table);
        const bool substitute = binding.table == Table::INPUT &&
                                view_.binding->input_as_holding &&
                                (functions & (1U << 3U)) != 0;
        if ((functions & (1U << function)) == 0 && !substitute) {
            binder_->refuse(CF_FUNCTION, address,
                            "point " + point.name + " needs function " +
                                std::to_string(function));
        }
        const std::uint16_t most = bit_table(binding.table)
                                       ? view_.binding->max_bits
                                       : view_.binding->max_registers;
        if (binding.count > most) {
            binder_->refuse(
                CF_PLAN, address,
                "device " + view_.device->name + ": range " +
                    range_text(ReadRange{
                        .kind = ReadRange::Kind::ATOMIC,
                        .space = static_cast<std::uint32_t>(binding.table),
                        .unit_id = binding.unit_id,
                        .first = binding.address,
                        .last = std::uint64_t{binding.address} + binding.count -
                                1}) +
                    " cannot be read in one request");
        }
    }

    Binder* binder_;
    DeviceView view_;
};

// CF-653: an identity check reads no side-effect or exclusive range (CS
// A.4, A.6). A keep-alive request is chosen outside them by the planner.
// The identity points are those after the file's points (D-147): the
// framework compiles `identify` itself only after `configure`.
void check_identity_reads(Binder& binder, NodeId device_node,
                          const CompiledDevice& device,
                          std::size_t first_identity) {
    for (std::size_t index = first_identity; index < device.points.size();
         ++index) {
        if (!device.points[index].protocol) {
            continue;
        }
        const auto& point =
            driver::protocol_data<ModbusPoint>(*device.points[index].protocol);
        for (const ReadRange& range : device.read_rules.ranges) {
            const bool reads = range.kind == ReadRange::Kind::SIDE_EFFECT ||
                               range.kind == ReadRange::Kind::EXCLUSIVE;
            const std::uint64_t last =
                std::uint64_t{point.address} + point.count - 1;
            if (reads &&
                range.space == static_cast<std::uint32_t>(point.table) &&
                range.unit_id == point.unit_id && range.first <= last &&
                point.address <= range.last) {
                binder.refuse(CF_SIDE_EFFECT_READ, device_node,
                              "device " + device.name + ": range " +
                                  range_text(range) +
                                  " cannot be read by an identity check");
            }
        }
    }
}

// One device: its keys, its points in the order of the file, then one
// point per identity check that reads an address (D-147).
void bind_device_and_points(Binder& binder, NodeId device_node,
                            ChannelType channel, CompiledDevice& device) {
    std::unique_ptr<ModbusDevice> binding =
        bind_device(binder, device_node, channel, device);
    const DeviceView view{
        .binding = binding.get(),
        .device = &device,
        .base = static_cast<std::uint8_t>(
            binder.integer(device_node, "address_base", 0, 1, 0).value_or(0))};
    PointBinder points(binder, view);
    std::size_t index = 0;
    for (const NodeId point_node : binder.items(device_node, "points")) {
        if (index >= device.points.size()) {
            binder.refuse(CF_VALUE, point_node, "more points than compiled");
            break;
        }
        points.bind(point_node, device.points[index++]);
    }
    const std::size_t first_identity = index;
    for (const NodeId check : binder.items(device_node, "identify")) {
        if (binder.child(check, "address") && index < device.points.size()) {
            points.bind(check, device.points[index++]);
        }
    }
    device.protocol = std::move(binding);
    check_identity_reads(binder, device_node, device, first_identity);
}

Status bind_all(const driver::DriverConfig& config, driver::CompiledConfig& out,
                driver::ConfigErrors& errors) {
    const Document& document = *config.document;
    Binder binder(document, config.tree, errors);
    std::size_t channel_index = 0;
    for (const NodeId item : binder.items(config.root, "channels")) {
        if (channel_index >= out.channels.size()) {
            binder.refuse(CF_VALUE, item,
                          "the file has more channels than compiled");
            break;
        }
        CompiledChannel& channel = out.channels[channel_index++];
        bind_channel(binder, item, channel);
        const auto& keys =
            driver::protocol_data<ModbusChannel>(*channel.protocol);
        std::size_t device_index = 0;
        for (const NodeId device_node : binder.items(item, "devices")) {
            if (device_index >= channel.devices.size()) {
                binder.refuse(CF_VALUE, device_node,
                              "more devices than compiled");
                break;
            }
            bind_device_and_points(binder, device_node, keys.type,
                                   channel.devices[device_index++]);
        }
    }
    if (!binder.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "a modbus binding is refused"};
    }
    return {};
}

}  // namespace

Status ModbusProtocol::configure(const driver::DriverConfig& config,
                                 driver::CompiledConfig& out,
                                 driver::ConfigErrors& errors) const noexcept {
    if (config.document == nullptr) {
        return {StatusCode::INVALID_ARGUMENT, "no configuration"};
    }
    // Allocation failure is out of memory, never a refusal and never a
    // throw across the interface (#299).
    try {
        return bind_all(config, out, errors);
    } catch (const std::bad_alloc&) {
        return {StatusCode::RESOURCE_EXHAUSTED,
                "out of memory binding the modbus configuration"};
    } catch (...) {
        return {StatusCode::INTERNAL,
                "unexpected failure binding the modbus configuration"};
    }
}

}  // namespace scada::drv_modbus
