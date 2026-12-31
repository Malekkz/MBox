// The Modbus protocol's `configure` (driver interface contract 2.2, 17;
// configuration schemas contract annex A; decision D-242): the keys of A.1
// to A.4 of every channel, device and point, bound into the protocol data
// of binding.h. A second line behind validation (CS 13.1): validation
// refuses the same trees first wherever it can, so a refusal here means the
// two disagree, and the check mode reports it at validation.

#include "binder.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/connections.h"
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
using detail::address_of;
using detail::ALL_FUNCTIONS;
using detail::Binder;
using detail::CF_FUNCTION;
using detail::CF_PLAN;
using detail::CF_SIDE_EFFECT_READ;
using detail::CF_VALUE;
using detail::MAX_ADDRESS;
using detail::MAX_UNIT_ID;
using detail::MAX_WRITE_REGISTERS;
using detail::Named;
using detail::range_text;
using detail::REGISTER_BITS;
using detail::TABLE_NAMES;
using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledPoint;
using driver::RawKind;
using driver::ReadRange;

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

// A `string`'s `padding` (CS A.2).
constexpr std::array<Named, 2> PADDINGS{{
    {"nul", static_cast<std::uint8_t>(Padding::NUL)},
    {"space", static_cast<std::uint8_t>(Padding::SPACE)},
}};

// A `string`'s `encoding` (CS A.2).
constexpr std::array<Named, 3> ENCODINGS{{
    {"ascii", static_cast<std::uint8_t>(Encoding::ASCII)},
    {"utf8", static_cast<std::uint8_t>(Encoding::UTF8)},
    {"latin1", static_cast<std::uint8_t>(Encoding::LATIN1)},
}};

// The extra register types of CS A.2, each with keys of its own.
struct TimeType {
    std::string_view name;
    RawType type;
};

constexpr std::array<Named, 8> DATE_FIELDS{{
    {"year", static_cast<std::uint8_t>(DateField::YEAR)},
    {"year2", static_cast<std::uint8_t>(DateField::YEAR2)},
    {"month", static_cast<std::uint8_t>(DateField::MONTH)},
    {"day", static_cast<std::uint8_t>(DateField::DAY)},
    {"hour", static_cast<std::uint8_t>(DateField::HOUR)},
    {"minute", static_cast<std::uint8_t>(DateField::MINUTE)},
    {"second", static_cast<std::uint8_t>(DateField::SECOND)},
    {"ms", static_cast<std::uint8_t>(DateField::MS)},
}};

constexpr std::int64_t MIN_MOD10K_REGISTERS = 2;
constexpr std::int64_t MAX_MOD10K_REGISTERS = 4;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t DECIMAL_BASE = 10;
constexpr unsigned WORD_BITS = 32;
constexpr unsigned LONG_BITS = 64;
constexpr std::uint8_t RAW_TIME_BITS = 64;
constexpr std::uint8_t DOUBLE_POINT_BITS = 2;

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
    const std::optional<std::int64_t> baud =
        binder.integer(keys, "baud", MIN_BAUD, MAX_BAUD, DEFAULT_BAUD);
    binding.baud = static_cast<std::uint32_t>(baud.value_or(DEFAULT_BAUD));
    // Only the standard terminal rates, as the schema lists them (CS A.1;
    // #136 c17.1, D-381): the transport sets no other, so a hand-written
    // expanded file with another is refused here, not at connect.
    if (const std::optional<NodeId> node = binder.child(keys, "baud");
        node && baud && !driver::is_standard_baud(binding.baud)) {
        binder.refuse(CF_VALUE, *node,
                      "baud " + std::to_string(binding.baud) +
                          " is not a standard terminal rate (CS A.1)");
    }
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

// The unit ids a device, its points and its read ranges may name (CS A.1,
// 0.24): 1 to 247 on `rtu` and `rtu_over_tcp`, whose frames reach a serial
// bus where 0 is a broadcast and 248 to 255 are reserved; 0 to 255 on `tcp`.
std::int64_t lowest_unit(const ModbusDevice& device) noexcept {
    return device.rtu ? RTU_MIN_UNIT_ID : 0;
}

std::int64_t highest_unit(const ModbusDevice& device) noexcept {
    return device.rtu ? RTU_MAX_UNIT_ID : MAX_UNIT_ID;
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
        const std::optional<std::int64_t> unit =
            binder.integer(item, "unit_id", lowest_unit(device),
                           highest_unit(device), std::int64_t{device.unit_id});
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
    binding->rtu = channel != ChannelType::TCP;
    if (!binder.child(node, "unit_id")) {
        binder.missing(node, "unit_id");
    } else if (const std::optional<std::int64_t> unit =
                   binder.integer(node, "unit_id", lowest_unit(*binding),
                                  highest_unit(*binding), std::nullopt)) {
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
        // A point's unit id follows its device's range (CS A.1).
        const std::optional<std::int64_t> unit = binder_->integer(
            address, "unit_id", lowest_unit(*view_.binding),
            highest_unit(*view_.binding), std::int64_t{view_.binding->unit_id});
        if (!unit) {
            return;
        }
        binding.unit_id = static_cast<std::uint8_t>(*unit);
        if (!binder_->child(address, "table") &&
            binder_->child(address, "on")) {
            if (bind_places(address, point, binding)) {
                check_read(address, point, binding);
            }
            return;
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
        read_orders(address, binding);
        const std::optional<NodeId> parts = binder_->child(address, "parts");
        const std::optional<NodeId> reg = binder_->child(address, "register");
        if (parts && reg) {
            binder_->not_allowed(*parts, "parts");
            return;
        }
        if (parts && word_order_beside_parts(address)) {
            return;
        }
        if (!parts && !reg) {
            binder_->missing(address, "register");
            return;
        }
        if (reg) {
            const std::optional<std::uint16_t> first =
                address_of(*binder_, *reg, "register", view_.base);
            if (!first) {
                return;
            }
            binding.address = *first;
        }
        if (bit_table(binding.table)) {
            if (parts) {
                binder_->not_allowed(*parts, "parts");
                return;
            }
            bind_bit_table(address, point, binding);
        } else if (!bind_register(address, point, binding)) {
            return;
        }
        if (parts) {
            if (!bind_parts(*parts, binding)) {
                return;
            }
        } else if (std::uint32_t{binding.address} + binding.count - 1 >
                   MAX_ADDRESS) {
            binder_->not_allowed(*reg, "register");
            return;
        }
        check_read(address, point, binding);
    }

    // `parts` gives the order of the registers itself, most significant
    // first: a `word_order` beside it is refused, never ignored (D-242).
    // True, with the refusal, when there is one.
    bool word_order_beside_parts(NodeId address) {
        const std::optional<NodeId> order =
            binder_->child(address, "word_order");
        if (order) {
            binder_->not_allowed(*order, "word_order");
        }
        return order.has_value();
    }

    // `byte_order` and `word_order` (CS A.2), big by default.
    void read_orders(NodeId address, ModbusPoint& binding) {
        constexpr auto BIG = static_cast<std::uint8_t>(Order::BIG);
        binding.byte_order = static_cast<Order>(
            binder_->word(address, "byte_order", ORDERS, BIG).value_or(BIG));
        binding.word_order = static_cast<Order>(
            binder_->word(address, "word_order", ORDERS, BIG).value_or(BIG));
    }

    // `parts`: one register each, most significant first, as many as the
    // raw type takes (CS A.2).
    bool bind_parts(NodeId node, ModbusPoint& binding) {
        const Document& document = binder_->document();
        const std::span<const NodeId> items =
            document.kind(node) == NodeKind::SEQUENCE
                ? document.items(node)
                : std::span<const NodeId>{};
        if (items.size() != binding.count || items.size() > MAX_PARTS ||
            binding.type == RawType::DATETIME ||
            binding.type == RawType::STRING || binding.type == RawType::BYTES ||
            binding.byte != Byte::NONE) {
            binder_->not_allowed(node, "parts");
            return false;
        }
        for (std::size_t index = 0; index < items.size(); ++index) {
            const std::optional<NodeId> reg =
                binder_->child(items[index], "register");
            if (!reg) {
                binder_->missing(items[index], "register");
                return false;
            }
            const std::optional<std::uint16_t> address =
                address_of(*binder_, *reg, "register", view_.base);
            if (!address) {
                return false;
            }
            binding.part_address.at(index) = *address;
        }
        binding.parts = static_cast<std::uint8_t>(items.size());
        binding.address = binding.part_address.front();
        return true;
    }

    // A double point given by its places (CS A.2): `on`, `off` and an
    // optional `fault`, each a bit of a register or a coil or input, all of
    // one table. The raw code is on × 2 + off, 3 with the fault set.
    bool bind_places(NodeId address, CompiledPoint& point,
                     ModbusPoint& binding) {
        std::uint8_t count = 0;
        for (const std::string_view key : {"on", "off", "fault"}) {
            const std::optional<NodeId> place = binder_->child(address, key);
            if (!place) {
                if (key != "fault") {
                    binder_->missing(address, key);
                    return false;
                }
                continue;
            }
            if (!bind_place(*place, key, count, binding)) {
                return false;
            }
            ++count;
        }
        binding.places = count;
        binding.address =
            *std::min_element(binding.place_address.begin(),
                              binding.place_address.begin() + count);
        binding.count = 1;
        binding.type = RawType::UINT16;
        point.rules.raw_kind = RawKind::UNSIGNED;
        point.rules.raw_width = DOUBLE_POINT_BITS;
        return true;
    }

    bool bind_place(NodeId place, std::string_view key, std::uint8_t index,
                    ModbusPoint& binding) {
        const std::optional<std::uint8_t> table =
            binder_->word(place, "table", TABLE_NAMES, std::nullopt);
        const std::optional<NodeId> reg = binder_->child(place, "register");
        if (!table || !reg) {
            if (!binder_->child(place, "table")) {
                binder_->missing(place, "table");
            }
            if (!reg) {
                binder_->missing(place, "register");
            }
            return false;
        }
        if (index > 0 && static_cast<Table>(*table) != binding.table) {
            binder_->refuse(CF_PLAN, place,
                            "device " + view_.device->name + ": the " +
                                std::string(key) +
                                " place is in another table: the double point "
                                "cannot be read in one request");
            return false;
        }
        binding.table = static_cast<Table>(*table);
        const std::optional<std::uint16_t> first =
            address_of(*binder_, *reg, "register", view_.base);
        if (!first) {
            return false;
        }
        binding.place_address.at(index) = *first;
        const std::optional<NodeId> bit = binder_->child(place, "bit");
        if (bit_table(binding.table) == bit.has_value()) {
            if (bit) {
                binder_->not_allowed(*bit, "bit");
            } else {
                binder_->missing(place, "bit");
            }
            return false;
        }
        if (bit) {
            const std::optional<std::int64_t> number =
                binder_->integer_at(*bit, "bit", 0, REGISTER_BITS - 1);
            if (!number || !has_bit_order(*bit)) {
                return false;
            }
            binding.place_bit.at(index) =
                numbered(static_cast<std::uint8_t>(*number), REGISTER_BITS);
        }
        return true;
    }

    void bind_bit_table(NodeId address, CompiledPoint& point,
                        ModbusPoint& binding) {
        for (const std::string_view key :
             {"bit", "field", "byte", "length", "encoding", "padding"}) {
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
        if (!keys_of_type(address, name)) {
            return false;
        }
        if (name == "mod10k" || name == "epoch" || name == "datetime" ||
            name == "string" || name == "bytes") {
            return bind_numbered_type(address, name, point, binding);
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

    // The keys that belong to one raw type only (CS A.2): `count` to
    // `mod10k`, `width` and `resolution` to `epoch`, `fields` to `datetime`.
    bool keys_of_type(NodeId address, std::string_view type) {
        struct Owned {
            std::string_view key;
            std::string_view type;
        };
        bool fits = true;
        for (const Owned& owned :
             {Owned{"count", "mod10k"}, Owned{"width", "epoch"},
              Owned{"resolution", "epoch"}, Owned{"fields", "datetime"},
              Owned{"encoding", "string"}, Owned{"padding", "string"}}) {
            if (const std::optional<NodeId> node =
                    binder_->child(address, owned.key);
                node && type != owned.type) {
                binder_->not_allowed(*node, owned.key);
                fits = false;
            }
        }
        // `length` belongs to `string` and `bytes`.
        if (const std::optional<NodeId> node =
                binder_->child(address, "length");
            node && type != "string" && type != "bytes") {
            binder_->not_allowed(*node, "length");
            fits = false;
        }
        return fits;
    }

    // `mod10k`, `epoch`, `datetime`, `string` and `bytes` (CS A.2): no
    // bit, field or byte of them.
    bool bind_numbered_type(NodeId address, std::string_view name,
                            CompiledPoint& point, ModbusPoint& binding) {
        for (const std::string_view key : {"bit", "field", "byte"}) {
            if (const std::optional<NodeId> node =
                    binder_->child(address, key)) {
                binder_->not_allowed(*node, key);
                return false;
            }
        }
        if (name == "mod10k") {
            return bind_mod10k(address, point, binding);
        }
        if (name == "epoch") {
            return bind_epoch(address, point, binding);
        }
        if (name == "string" || name == "bytes") {
            return bind_string(address, name == "bytes", point, binding);
        }
        return bind_datetime(address, point, binding);
    }

    // `string` (in `encoding`, `ascii` by default, its `padding` stripped)
    // or `bytes`, of `length`
    // 1 to 256 bytes in as many registers as they fill, in `byte_order`
    // and `word_order` (CS A.2; D-256). A raw STRING; its width says
    // nothing.
    bool bind_string(NodeId address, bool bytes, CompiledPoint& point,
                     ModbusPoint& binding) {
        if (!binder_->child(address, "length")) {
            binder_->missing(address, "length");
            return false;
        }
        const std::optional<std::int64_t> length = binder_->integer(
            address, "length", 1, MAX_STRING_BYTES, std::nullopt);
        if (!length) {
            return false;
        }
        constexpr auto ASCII = static_cast<std::uint8_t>(Encoding::ASCII);
        const std::optional<std::uint8_t> encoding =
            bytes ? std::optional(ASCII)
                  : binder_->word(address, "encoding", ENCODINGS, ASCII);
        if (!encoding) {
            return false;
        }
        // Without `padding`, a string's NULs at its end are stripped (CS
        // A.2 as of 0.20); a `bytes` value takes no `padding`.
        constexpr auto NUL = static_cast<std::uint8_t>(Padding::NUL);
        const std::optional<std::uint8_t> padding =
            bytes ? std::optional(NUL)
                  : binder_->word(address, "padding", PADDINGS, NUL);
        if (!padding) {
            return false;
        }
        binding.padding = static_cast<Padding>(*padding);
        binding.type = bytes ? RawType::BYTES : RawType::STRING;
        binding.length = static_cast<std::uint16_t>(*length);
        binding.count = static_cast<std::uint16_t>((*length + 1) / 2);
        binding.encoding = static_cast<Encoding>(*encoding);
        point.rules.raw_kind = RawKind::STRING;
        point.rules.raw_width = 0;
        return true;
    }

    // `mod10k` with `count` registers of 0 to 9,999 each.
    bool bind_mod10k(NodeId address, CompiledPoint& point,
                     ModbusPoint& binding) {
        if (!binder_->child(address, "count")) {
            binder_->missing(address, "count");
            return false;
        }
        const std::optional<std::int64_t> count =
            binder_->integer(address, "count", MIN_MOD10K_REGISTERS,
                             MAX_MOD10K_REGISTERS, std::nullopt);
        if (!count) {
            return false;
        }
        binding.type = RawType::MOD10K;
        binding.count = static_cast<std::uint16_t>(*count);
        point.rules.raw_kind = RawKind::UNSIGNED;
        point.rules.raw_width =
            static_cast<std::uint8_t>(REGISTER_BITS * binding.count);
        // At most 10^16 - 1 with 4 registers: an INT64 (CS 4.7; D-398).
        point.rules.fits_int64 = true;
        return true;
    }

    // `epoch` of `width` 32 or 64 bits in steps of `resolution` (`1s`,
    // `1ms` or `<n>ns`).
    bool bind_epoch(NodeId address, CompiledPoint& point,
                    ModbusPoint& binding) {
        const std::optional<NodeId> width = binder_->child(address, "width");
        const std::optional<NodeId> resolution =
            binder_->child(address, "resolution");
        if (!width || !resolution) {
            binder_->missing(address, width ? "resolution" : "width");
            return false;
        }
        const std::optional<std::int64_t> bits =
            binder_->integer_at(*width, "width", WORD_BITS, LONG_BITS);
        if (!bits || (*bits != WORD_BITS && *bits != LONG_BITS)) {
            if (bits) {
                binder_->not_allowed(*width, "width");
            }
            return false;
        }
        const std::optional<std::int64_t> step = resolution_ns(*resolution);
        if (!step) {
            binder_->not_allowed(*resolution, "resolution");
            return false;
        }
        binding.type = RawType::EPOCH;
        binding.count = static_cast<std::uint16_t>(*bits / REGISTER_BITS);
        binding.resolution_ns = *step;
        point.rules.raw_kind = RawKind::TIME;
        point.rules.raw_width = static_cast<std::uint8_t>(*bits);
        return true;
    }

    // `1s`, `1ms` or a whole number of nanoseconds from 1 to 10^9 (`<n>ns`).
    [[nodiscard]] std::optional<std::int64_t> resolution_ns(NodeId node) const {
        const std::string_view text = binder_->scalar(node);
        if (text == "1s") {
            return NS_PER_S;
        }
        if (text == "1ms") {
            return NS_PER_MS;
        }
        if (text.size() < 3 || !text.ends_with("ns")) {
            return std::nullopt;
        }
        std::int64_t value = 0;
        for (const char digit : text.substr(0, text.size() - 2)) {
            if (digit < '0' || digit > '9' || value > NS_PER_S) {
                return std::nullopt;
            }
            value = (value * DECIMAL_BASE) + (digit - '0');
        }
        if (value < 1 || value > NS_PER_S) {
            return std::nullopt;
        }
        return value;
    }

    // `datetime`: one field per register from `register` on, in the order
    // listed, each at most once, with a year (`year` or `year2`), a month
    // and a day (D-242).
    bool bind_datetime(NodeId address, CompiledPoint& point,
                       ModbusPoint& binding) {
        const std::optional<NodeId> fields = binder_->child(address, "fields");
        if (!fields) {
            binder_->missing(address, "fields");
            return false;
        }
        const Document& document = binder_->document();
        const std::span<const NodeId> items =
            document.kind(*fields) == NodeKind::SEQUENCE
                ? document.items(*fields)
                : std::span<const NodeId>{};
        if (items.empty() || items.size() > MAX_DATE_FIELDS) {
            binder_->not_allowed(*fields, "fields");
            return false;
        }
        std::uint32_t seen = 0;
        for (std::size_t index = 0; index < items.size(); ++index) {
            const std::string_view text = binder_->scalar(items[index]);
            const auto* field = std::find_if(
                DATE_FIELDS.begin(), DATE_FIELDS.end(),
                [&](const Named& each) { return each.name == text; });
            const std::uint32_t bit =
                field == DATE_FIELDS.end() ? 0U : 1U << field->value;
            if (bit == 0 || (seen & bit) != 0) {
                binder_->not_allowed(items[index], "fields");
                return false;
            }
            seen |= bit;
            binding.fields.at(index) = static_cast<DateField>(field->value);
        }
        const auto has = [seen](DateField field) {
            return (seen & (1U << static_cast<unsigned>(field))) != 0;
        };
        const bool one_year = has(DateField::YEAR) != has(DateField::YEAR2);
        if (!one_year || !has(DateField::MONTH) || !has(DateField::DAY)) {
            binder_->not_allowed(*fields, "fields");
            return false;
        }
        binding.type = RawType::DATETIME;
        binding.field_count = static_cast<std::uint8_t>(items.size());
        binding.count = binding.field_count;
        point.rules.raw_kind = RawKind::TIME;
        point.rules.raw_width = RAW_TIME_BITS;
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
    // cannot hold (CF-650): wider than a request of its table, or, for a
    // value of several places (`parts`, a double point), places that one
    // request cannot read together (the CS 0.19 erratum of CF-650, D-242).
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
        std::array<std::uint16_t, MAX_PARTS> places{};
        const std::size_t count = places_of(binding, places);
        const std::span<std::uint16_t> sorted = std::span(places).first(count);
        std::sort(sorted.begin(), sorted.end());
        const std::uint64_t first =
            count == 0 ? binding.address : sorted.front();
        const std::uint64_t last =
            count == 0 ? std::uint64_t{binding.address} + binding.count - 1
                       : sorted.back();
        if (last - first + 1 > table_limit(binding.table) ||
            !gaps_readable(sorted, binding)) {
            binder_->refuse(
                CF_PLAN, address,
                "device " + view_.device->name + ": range " +
                    range_text(ReadRange{
                        .kind = ReadRange::Kind::ATOMIC,
                        .space = static_cast<std::uint32_t>(binding.table),
                        .unit_id = binding.unit_id,
                        .first = first,
                        .last = last}) +
                    " cannot be read in one request (point " + point.name +
                    ")");
        }
    }

    // The places of a value of several (`parts`, a double point's), or 0
    // for a value of adjacent units.
    static std::size_t places_of(const ModbusPoint& binding,
                                 std::array<std::uint16_t, MAX_PARTS>& out) {
        if (binding.parts > 0) {
            std::copy_n(binding.part_address.begin(), binding.parts,
                        out.begin());
            return binding.parts;
        }
        std::copy_n(binding.place_address.begin(), binding.places, out.begin());
        return binding.places;
    }

    [[nodiscard]] std::uint64_t table_limit(Table table) const noexcept {
        return bit_table(table) ? view_.binding->max_bits
                                : view_.binding->max_registers;
    }

    // Each gap between sorted places is one a request may bridge: within
    // the table's `max_gap` (none on a bit table, none with `illegal`), and
    // touching no range (the planner never bridges a gap that touches one).
    [[nodiscard]] bool gaps_readable(std::span<const std::uint16_t> sorted,
                                     const ModbusPoint& binding) const {
        const std::uint64_t gap =
            bit_table(binding.table) ||
                    view_.binding->gap_policy == GapPolicy::ILLEGAL
                ? 0
                : view_.binding->max_gap;
        for (std::size_t index = 1; index < sorted.size(); ++index) {
            const std::uint64_t low = sorted[index - 1];
            const std::uint64_t high = sorted[index];
            if (high - low <= 1) {
                continue;
            }
            if (high - low - 1 > gap) {
                return false;
            }
            for (const ReadRange& range : view_.device->read_rules.ranges) {
                if (range.kind != ReadRange::Kind::ATOMIC &&
                    range.space == static_cast<std::uint32_t>(binding.table) &&
                    range.unit_id == binding.unit_id && range.first < high &&
                    range.last > low) {
                    return false;
                }
            }
        }
        return true;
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
    const std::span<const NodeId> point_nodes =
        binder.items(device_node, "points");
    for (const NodeId point_node : point_nodes) {
        if (index >= device.points.size()) {
            binder.refuse(CF_VALUE, point_node, "more points than compiled");
            break;
        }
        points.bind(point_node, device.points[index++]);
    }
    // The outputs the framework placed on the file's points (D-185): their
    // write lists, bound and checked. Every list `configure` accepts is one
    // `encode` sends, so no output is held by the protocol (D-257).
    for (driver::CompiledOutput& output : device.outputs) {
        if (output.point < point_nodes.size() &&
            output.point < device.points.size()) {
            detail::bind_writes(binder, point_nodes[output.point],
                                device.points[output.point], *binding,
                                view.base, output);
        }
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
