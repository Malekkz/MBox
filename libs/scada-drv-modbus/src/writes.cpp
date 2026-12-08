// The write lists of a Modbus output (configuration schemas contract annex
// A.5; driver interface contract 8.3 to 8.5; decision D-242), compiled as
// data: where each write goes and what it carries. Nothing here puts a
// write on the wire: `encode` refuses every write until the write path
// (slice f), and the driver refuses every command to a Modbus output until
// then (D-244).

#include "binder.h"
#include "scada/common/result.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/raw_value.h"
#include "scada/drv_modbus/binding.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace scada::drv_modbus::detail {

namespace {

using driver::CompiledOutput;
using driver::CompiledPoint;
using driver::OutputKind;
using driver::RawKind;
using driver::WriteList;
using driver::WriteStep;

constexpr std::uint16_t CF_ENCODING = 652;

constexpr std::uint8_t WRITE_COIL = 5;
constexpr std::uint8_t WRITE_REGISTER = 6;
constexpr std::uint8_t WRITE_COILS = 15;
constexpr std::uint8_t WRITE_REGISTERS = 16;

// The register types a `write.type` may name (CS A.5), with their kind,
// width and registers.
struct WriteTypeInfo {
    std::string_view name;
    RawKind kind;
    std::uint8_t width;
    std::uint16_t registers;
};

constexpr std::array<WriteTypeInfo, 8> WRITE_TYPES{{
    {"int16", RawKind::SIGNED, 16, 1},
    {"uint16", RawKind::UNSIGNED, 16, 1},
    {"int32", RawKind::SIGNED, 32, 2},
    {"uint32", RawKind::UNSIGNED, 32, 2},
    {"int64", RawKind::SIGNED, 64, 4},
    {"uint64", RawKind::UNSIGNED, 64, 4},
    {"float32", RawKind::FLOAT, 32, 2},
    {"float64", RawKind::FLOAT, 64, 4},
}};

// Where one write goes: a table, its first unit, the units the request
// carries and the bits of the value.
struct Place {
    Table table = Table::HOLDING;
    std::uint16_t first = 0;
    std::uint16_t count = 1;
    std::uint8_t width = 0;
};

class WriteBinder {
public:
    WriteBinder(Binder& binder, const ModbusDevice& device, std::uint8_t base,
                const CompiledPoint& target, ModbusPoint& point)
        : binder_(&binder),
          device_(&device),
          base_(base),
          target_(&target),
          point_(&point) {}

    void bind(NodeId point_node, CompiledOutput& output) {
        const std::optional<NodeId> address =
            binder_->child(point_node, "address");
        if (!address) {
            return;  // refused by the point binder already
        }
        const std::optional<NodeId> write = binder_->child(*address, "write");
        const NodeId place_node = write.value_or(*address);
        if (write && !function_of(*write)) {
            return;
        }
        if (write && !exclusive(*write)) {
            return;
        }
        const std::optional<std::uint16_t> quantity =
            write ? quantity_of(*write) : std::nullopt;
        if (write && binder_->child(*write, "quantity") && !quantity) {
            return;
        }
        if (write) {
            if (const std::optional<NodeId> on_node =
                    binder_->child(*write, "on")) {
                output.on = encoding(*on_node, output.name);
                if (const std::optional<NodeId> off =
                        binder_->child(*write, "off")) {
                    output.off = encoding(*off, output.name);
                }
                return;
            }
            if (const std::optional<NodeId> fixed =
                    binder_->child(*write, "value")) {
                fixed_value(*fixed, quantity, output);
                return;
            }
            if (const std::optional<NodeId> values =
                    binder_->child(*write, "values")) {
                coded_values(*values, quantity, output);
                return;
            }
            if (const std::optional<NodeId> mask =
                    binder_->child(*write, "mask")) {
                masked(*mask, output);
                return;
            }
        }
        plain(place_node, write, quantity, output);
    }

private:
    // `write.function` (CS A.5): it must fit the target's table and be one
    // the device supports (CF-651).
    bool function_of(NodeId write) {
        const std::optional<NodeId> node = binder_->child(write, "function");
        if (!node || binder_->scalar(*node) == "auto") {
            return true;
        }
        const std::optional<std::int64_t> function =
            binder_->integer_at(*node, "function", WRITE_COIL, WRITE_REGISTERS);
        if (!function) {
            return false;
        }
        const auto code = static_cast<std::uint8_t>(*function);
        const bool coil = code == WRITE_COIL || code == WRITE_COILS;
        const bool registers =
            code == WRITE_REGISTER || code == WRITE_REGISTERS;
        if (!coil && !registers) {
            binder_->not_allowed(*node, "function");
            return false;
        }
        if (coil != (point_->table == Table::COIL)) {
            encoding_refused(*node, "function " + std::to_string(code) +
                                        " does not write table " +
                                        table_name(point_->table));
            return false;
        }
        if ((device_->functions & (1U << code)) == 0) {
            binder_->refuse(CF_FUNCTION, *node,
                            "point " + target_->name + " needs function " +
                                std::to_string(code));
            return false;
        }
        point_function_ = code;
        point_->write_function = code;
        return true;
    }

    // `value`, `values`, `on` with `off`, and `mask` exclude each other.
    bool exclusive(NodeId write) {
        std::size_t given = 0;
        for (const std::string_view key : {"value", "values", "on", "mask"}) {
            if (binder_->child(write, key)) {
                ++given;
            }
        }
        if (binder_->child(write, "off") && !binder_->child(write, "on")) {
            binder_->missing(write, "on");
            return false;
        }
        if (given > 1) {
            binder_->refuse(CF_VALUE, write,
                            "write: value, values, on and off, and mask "
                            "exclude each other");
            return false;
        }
        return true;
    }

    std::optional<std::uint16_t> quantity_of(NodeId write) {
        const std::optional<NodeId> node = binder_->child(write, "quantity");
        if (!node) {
            return std::nullopt;
        }
        const std::optional<std::int64_t> quantity = binder_->integer_at(
            *node, "quantity", 1, device_->max_write_registers);
        if (!quantity) {
            return std::nullopt;
        }
        if (point_->table != Table::HOLDING) {
            encoding_refused(*node, "a quantity writes registers, not table " +
                                        table_name(point_->table));
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(*quantity);
    }

    // The target's own place: a coil, or its registers (or `quantity` of
    // them), the value `width` bits wide.
    std::optional<Place> own_place(NodeId place_node, std::uint16_t registers,
                                   std::uint8_t width,
                                   std::optional<std::uint16_t> quantity) {
        if (point_->table == Table::DISCRETE || point_->table == Table::INPUT) {
            encoding_refused(place_node, "table " + table_name(point_->table) +
                                             " cannot be written");
            return std::nullopt;
        }
        if (point_->parts > 0 || point_->places > 0) {
            encoding_refused(place_node,
                             "a value of several places cannot be "
                             "written in one request");
            return std::nullopt;
        }
        if (point_->table == Table::COIL) {
            return Place{.table = Table::COIL,
                         .first = point_->address,
                         .count = 1,
                         .width = 1};
        }
        const std::uint16_t count = quantity.value_or(registers);
        if (count < registers || count > device_->max_write_registers ||
            std::uint32_t{point_->address} + count > TABLE_UNITS) {
            encoding_refused(
                place_node, "the write takes " + std::to_string(count) +
                                " registers, not " + std::to_string(registers) +
                                " to " +
                                std::to_string(device_->max_write_registers));
            return std::nullopt;
        }
        return Place{.table = Table::HOLDING,
                     .first = point_->address,
                     .count = count,
                     .width = width};
    }

    // No encoding: the order's raw value at the target (8.4), in the width
    // of `write.type` when given. A bit, a field or a byte of a register has
    // no such list: the framework refuses an output that needs one (D-181).
    void plain(NodeId place_node, std::optional<NodeId> write,
               std::optional<std::uint16_t> quantity, CompiledOutput& output) {
        // A double point of several places has no one place to write the
        // order's value to: refused here (CF-652, D-242), not left to the
        // framework's CF-641 for an output with no list.
        if (point_->places > 0) {
            encoding_refused(place_node,
                             "a double point of several places cannot be "
                             "written without an encoding");
            return;
        }
        if (point_->bit != NO_BIT || point_->field_lo != NO_BIT ||
            point_->byte != Byte::NONE) {
            return;
        }
        std::uint16_t registers = point_->count;
        std::uint8_t width = target_->rules.raw_width;
        if (write) {
            if (const std::optional<NodeId> type =
                    binder_->child(*write, "type")) {
                const std::string_view name = binder_->scalar(*type);
                const auto* info =
                    std::find_if(WRITE_TYPES.begin(), WRITE_TYPES.end(),
                                 [&](const WriteTypeInfo& each) {
                                     return each.name == name;
                                 });
                if (info == WRITE_TYPES.end() ||
                    point_->table != Table::HOLDING) {
                    encoding_refused(*type, "type " + std::string(name) +
                                                " cannot be written here");
                    return;
                }
                output.write_type =
                    driver::WriteType{.kind = info->kind, .width = info->width};
                registers = info->registers;
                width = info->width;
            }
        }
        if (point_->type == RawType::MOD10K || point_->type == RawType::EPOCH ||
            point_->type == RawType::DATETIME ||
            point_->type == RawType::STRING || point_->type == RawType::BYTES) {
            encoding_refused(place_node,
                             "a value of this raw type cannot be written");
            return;
        }
        const std::optional<Place> place =
            own_place(place_node, registers, width, quantity);
        if (place) {
            output.value =
                one_step(place_node, *place, WriteStep::Carries::VALUE, 0);
        }
    }

    // `value`: one fixed pattern, whatever is commanded (a `trigger`, a
    // `pulse`, a "write anything to act" register).
    void fixed_value(NodeId node, std::optional<std::uint16_t> quantity,
                     CompiledOutput& output) {
        const std::optional<Place> place =
            own_place(node, point_->count, own_width(), quantity);
        if (!place) {
            return;
        }
        const std::optional<std::uint64_t> pattern = pattern_of(node, *place);
        if (pattern) {
            output.on =
                one_step(node, *place, WriteStep::Carries::FIXED, *pattern);
        }
    }

    // `values`: a pattern per commanded value: `true` and `false` for a
    // single, 2 (on) and 1 (off) for a double, 1 (raise) and -1 (lower) for
    // a step (CS 7.2).
    void coded_values(NodeId values, std::optional<std::uint16_t> quantity,
                      CompiledOutput& output) {
        const std::optional<Place> place =
            own_place(values, point_->count, own_width(), quantity);
        if (!place) {
            return;
        }
        std::string_view on_key;
        std::string_view off_key;
        switch (output.kind) {
            case OutputKind::SINGLE:
                on_key = "true";
                off_key = "false";
                break;
            case OutputKind::DOUBLE:
                on_key = "2";
                off_key = "1";
                break;
            case OutputKind::STEP:
                on_key = "1";
                off_key = "-1";
                break;
            case OutputKind::SETPOINT:
            case OutputKind::PULSE:
            case OutputKind::TRIGGER:
                encoding_refused(values,
                                 "values cannot encode output " + output.name);
                return;
        }
        for (const conf::Entry& entry : binder_->document().entries(values)) {
            const std::string_view key = binder_->document().text(entry.key);
            if (key != on_key && key != off_key) {
                binder_->not_allowed(entry.key, "values");
                continue;
            }
            const std::optional<std::uint64_t> pattern =
                pattern_of(entry.value, *place);
            if (pattern) {
                (key == on_key ? output.on : output.off) = one_step(
                    entry.value, *place, WriteStep::Carries::FIXED, *pattern);
            }
        }
    }

    // `mask`: the bits this point sets in a whole-word command register,
    // the others 0; on only (CS A.5).
    void masked(NodeId mask, CompiledOutput& output) {
        if (point_->table != Table::HOLDING || point_->count != 1 ||
            point_->parts > 0) {
            encoding_refused(mask, "a mask writes one holding register");
            return;
        }
        const Place place{.table = Table::HOLDING,
                          .first = point_->address,
                          .count = 1,
                          .width = REGISTER_BITS};
        const std::optional<std::uint64_t> pattern = pattern_of(mask, place);
        if (pattern) {
            output.on =
                one_step(mask, place, WriteStep::Carries::FIXED, *pattern);
        }
    }

    // `on` or `off`: `{ table, register, value }` of its own.
    WriteList encoding(NodeId node, const std::string& output) {
        const std::optional<std::uint8_t> table =
            binder_->word(node, "table", TABLE_NAMES, std::nullopt);
        const std::optional<NodeId> reg = binder_->child(node, "register");
        const std::optional<NodeId> value = binder_->child(node, "value");
        if (!table || !reg || !value) {
            for (const std::string_view key : {"table", "register", "value"}) {
                if (!binder_->child(node, key)) {
                    binder_->missing(node, key);
                }
            }
            return {};
        }
        const auto kind = static_cast<Table>(*table);
        if (kind == Table::DISCRETE || kind == Table::INPUT) {
            encoding_refused(node, "output " + output + " cannot write table " +
                                       table_name(kind));
            return {};
        }
        const std::optional<std::uint16_t> first =
            address_of(*binder_, *reg, "register", base_);
        if (!first) {
            return {};
        }
        const Place place{
            .table = kind,
            .first = *first,
            .count = 1,
            .width = kind == Table::COIL
                         ? std::uint8_t{1}
                         : static_cast<std::uint8_t>(REGISTER_BITS)};
        if (point_function_ != 0 &&
            (point_function_ == WRITE_COIL || point_function_ == WRITE_COILS) !=
                (kind == Table::COIL)) {
            encoding_refused(node,
                             "function " + std::to_string(point_function_) +
                                 " does not write table " + table_name(kind));
            return {};
        }
        const std::optional<std::uint64_t> pattern = pattern_of(*value, place);
        if (!pattern) {
            return {};
        }
        return one_step(node, place, WriteStep::Carries::FIXED, *pattern);
    }

    // The function a write of `place` needs, with the substitutions of CS
    // A.1 (16 for 6; repeated 5 for 15 has no use for one coil), or the
    // point's own `write.function` (CF-651).
    bool function_supported(NodeId node, const Place& place) {
        if (point_function_ != 0) {
            return true;  // checked by function_of
        }
        const std::uint32_t functions = device_->functions;
        const auto has = [functions](std::uint8_t code) {
            return (functions & (1U << code)) != 0;
        };
        std::uint8_t needed = WRITE_REGISTERS;
        bool supported = has(WRITE_REGISTERS);
        if (place.table == Table::COIL) {
            needed = WRITE_COIL;
            supported = has(WRITE_COIL) || has(WRITE_COILS);
        } else if (place.count == 1) {
            needed = WRITE_REGISTER;
            supported = has(WRITE_REGISTER) || has(WRITE_REGISTERS);
        }
        if (!supported) {
            binder_->refuse(CF_FUNCTION, node,
                            "point " + target_->name + " needs function " +
                                std::to_string(needed));
        }
        return supported;
    }

    [[nodiscard]] std::uint8_t own_width() const noexcept {
        return point_->table == Table::COIL
                   ? std::uint8_t{1}
                   : static_cast<std::uint8_t>(REGISTER_BITS * point_->count);
    }

    // A fixed pattern of the place's width: a coil takes 0 or 1 (CF-652 for
    // a value wider than its place).
    std::optional<std::uint64_t> pattern_of(NodeId node, const Place& place) {
        const unsigned width =
            place.table == Table::COIL ? 1U : REGISTER_BITS * place.count;
        const Result<std::uint64_t> pattern = conf::to_raw_pattern(
            binder_->document(), node,
            width > driver::RAW_MAX_WIDTH ? driver::RAW_MAX_WIDTH : width);
        if (!pattern.ok()) {
            encoding_refused(node, "value " + binder_->scalar_text(node) +
                                       " is wider than its " +
                                       table_name(place.table));
            return std::nullopt;
        }
        return pattern.value();
    }

    // A list of one write at `place`, refused at `node` when the device
    // supports no function that writes it.
    WriteList one_step(NodeId node, const Place& place,
                       WriteStep::Carries carries, std::uint64_t pattern) {
        if (!function_supported(node, place)) {
            return {};
        }
        WriteList list;
        list.steps[0] =
            WriteStep{.space = static_cast<std::uint32_t>(place.table),
                      .unit_id = point_->unit_id,
                      .first = place.first,
                      .count = place.count,
                      .carries = carries,
                      .pattern = pattern,
                      .width = place.width};
        list.size = 1;
        return list;
    }

    void encoding_refused(NodeId node, const std::string& reason) {
        binder_->refuse(CF_ENCODING, node,
                        "point " + target_->name + ": " + reason);
    }

    static constexpr std::uint32_t TABLE_UNITS = 65'536;

    Binder* binder_;
    const ModbusDevice* device_;
    std::uint8_t base_;
    const CompiledPoint* target_;
    ModbusPoint* point_;
    std::uint8_t point_function_ = 0;
};

}  // namespace

void bind_writes(Binder& binder, NodeId point_node, CompiledPoint& target,
                 const ModbusDevice& device, std::uint8_t base,
                 CompiledOutput& output) {
    auto* point = dynamic_cast<ModbusPoint*>(target.protocol.get());
    if (point == nullptr) {
        return;
    }
    WriteBinder(binder, device, base, target, *point).bind(point_node, output);
}

}  // namespace scada::drv_modbus::detail
