#ifndef SCADA_DRIVER_SRC_COMPILE_READER_H
#define SCADA_DRIVER_SRC_COMPILE_READER_H

// The compile step's reader of the expanded file (D-185), shared by its
// passes: typed reads of one key with the contract's range, each refusal
// placed as validation places it (`expanded_diagnostic`).

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compile.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/types.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::driver::detail {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;

// A key's range as the contract states it (4.6, 4.7); validation refused a
// value outside it already, so a refusal here is a second line.
struct Range {
    std::int64_t lo;
    std::int64_t hi;
};

// Reads the framework's keys of one expanded tree, refusing a value it
// cannot take with its place (`expanded_diagnostic`).
class Reader {
public:
    Reader(const conf::ExpandedTree& tree, conf::Diagnostics& errors)
        : tree_(&tree), document_(&tree.document), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const Document& document() const noexcept {
        return *document_;
    }

    // The diagnostic a refusal at `node` would add, placed as validation
    // places it; for a refusal decided after the file is freed.
    [[nodiscard]] conf::Diagnostic diagnostic(std::uint16_t code, NodeId node,
                                              std::string message) const {
        return conf::expanded_diagnostic(*tree_, code, node,
                                         std::move(message));
    }

    void refuse(std::uint16_t code, NodeId node, std::string message) {
        ok_ = false;
        errors_->add(
            conf::expanded_diagnostic(*tree_, code, node, std::move(message)));
    }

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    // The items of the sequence at `key`; none if there is no sequence.
    [[nodiscard]] std::span<const NodeId> items(NodeId map,
                                                std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SEQUENCE) {
            return {};
        }
        return document_->items(*node);
    }

    // The text of the scalar at `key`, or nothing.
    [[nodiscard]] std::optional<std::string_view> text(
        NodeId map, std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SCALAR) {
            return std::nullopt;
        }
        return document_->text(*node);
    }

    // A required name.
    std::string name(NodeId map, std::string_view what) {
        const std::optional<std::string_view> found = text(map, "name");
        if (!found || found->empty()) {
            refuse(FRAMEWORK_REFUSAL_MISSING, map,
                   std::string(what) + " has no name");
            return {};
        }
        return std::string(*found);
    }

    std::int64_t duration(NodeId map, std::string_view key,
                          std::int64_t fallback, Range range) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        return duration_at(*node, key, range).value_or(fallback);
    }

    std::optional<std::int64_t> duration_at(NodeId node, std::string_view key,
                                            Range range) {
        const Result<std::int64_t> read =
            conf::to_duration_ns(*document_, node);
        if (!read.ok() || read.value() < range.lo || read.value() > range.hi) {
            refuse(FRAMEWORK_REFUSAL_VALUE, node,
                   "`" + std::string(key) + "` is not a duration in range");
            return std::nullopt;
        }
        return read.value();
    }

    std::int64_t integer(NodeId map, std::string_view key,
                         std::int64_t fallback, Range range) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        return integer_at(*node, key, range).value_or(fallback);
    }

    std::optional<std::int64_t> integer_at(NodeId node, std::string_view key,
                                           Range range) {
        const Result<std::int64_t> read = conf::to_int64(*document_, node);
        if (!read.ok() || read.value() < range.lo || read.value() > range.hi) {
            refuse(FRAMEWORK_REFUSAL_VALUE, node,
                   "`" + std::string(key) + "` is not an integer in range");
            return std::nullopt;
        }
        return read.value();
    }

    bool boolean(NodeId map, std::string_view key, bool fallback) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return fallback;
        }
        const Result<bool> read = conf::to_bool(*document_, *node);
        if (!read.ok()) {
            refuse(FRAMEWORK_REFUSAL_VALUE, *node,
                   "`" + std::string(key) + "` is not true or false");
            return fallback;
        }
        return read.value();
    }

    // A number as binary64: an integer form exactly when it fits int64,
    // else the decimal; nothing when it is no number.
    [[nodiscard]] std::optional<double> decimal_at(NodeId node) const {
        if (conf::is_integer_form(*document_, node)) {
            const Result<std::int64_t> whole = conf::to_int64(*document_, node);
            if (whole.ok()) {
                return static_cast<double>(whole.value());
            }
        }
        const Result<double> read = conf::to_decimal(*document_, node);
        return read.ok() ? std::optional<double>(read.value()) : std::nullopt;
    }

    // The scalar at `node` as a value of `type`, exactly (a bound is never
    // rounded to a double unless the type is FLOAT64); refused otherwise.
    std::optional<TagValue> value_at(NodeId node, tag::TagType type) {
        switch (type) {
            case tag::TagType::BOOL:
                if (const Result<bool> read = conf::to_bool(*document_, node);
                    read.ok()) {
                    return bool_value(read.value());
                }
                break;
            case tag::TagType::INT64:
                if (const Result<std::int64_t> read =
                        conf::to_int64(*document_, node);
                    read.ok()) {
                    return int64_value(read.value());
                }
                break;
            case tag::TagType::UINT64:
                if (const Result<std::uint64_t> read =
                        conf::to_uint64(*document_, node);
                    read.ok()) {
                    return uint64_value(read.value());
                }
                break;
            case tag::TagType::FLOAT64:
                if (const std::optional<double> read = decimal_at(node)) {
                    return float64_value(*read);
                }
                break;
            case tag::TagType::STRING:
                break;
        }
        refuse(FRAMEWORK_REFUSAL_VALUE, node,
               "the value is not of the point's type");
        return std::nullopt;
    }

private:
    const conf::ExpandedTree* tree_;
    const Document* document_;
    conf::Diagnostics* errors_;
    bool ok_ = true;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_COMPILE_READER_H
