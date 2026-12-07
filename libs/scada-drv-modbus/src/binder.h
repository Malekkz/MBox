#ifndef SCADA_DRV_MODBUS_SRC_BINDER_H
#define SCADA_DRV_MODBUS_SRC_BINDER_H

// What the Modbus `configure` shares between its source files (D-242): the
// codes it gives, the reader of the expanded file's keys, and the place of
// each refusal. Internal to libscada-drv-modbus.

#include "scada/common/result.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/drv_modbus/binding.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::drv_modbus::detail {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;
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

inline std::string table_name(Table table) {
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

// A range's text in a message: `holding 10 to 13 of unit 1`.
inline std::string range_text(const ReadRange& range) {
    return table_name(static_cast<Table>(range.space)) + " " +
           std::to_string(range.first) + " to " + std::to_string(range.last) +
           " of unit " + std::to_string(range.unit_id);
}

// The device's address of a register as written: `register` minus
// `address_base` (CS A.1), within the table.
inline std::optional<std::uint16_t> address_of(Binder& binder, NodeId node,
                                               std::string_view key,
                                               std::uint8_t base) {
    const std::optional<std::int64_t> written =
        binder.integer_at(node, key, base, MAX_ADDRESS + base);
    if (!written) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(*written - base);
}

// The write lists of `output` (CS A.5) from its target point's file node
// (`point_node`), bound as `target` by the point binder of the same device
// (writes.cpp). Refuses with CF-641, CF-642, CF-651 and CF-652.
void bind_writes(Binder& binder, NodeId point_node,
                 driver::CompiledPoint& target, const ModbusDevice& device,
                 std::uint8_t base, driver::CompiledOutput& output);

}  // namespace scada::drv_modbus::detail

#endif  // SCADA_DRV_MODBUS_SRC_BINDER_H
