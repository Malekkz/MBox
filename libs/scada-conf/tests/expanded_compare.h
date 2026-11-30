#ifndef SCADA_CONF_TESTS_EXPANDED_COMPARE_H
#define SCADA_CONF_TESTS_EXPANDED_COMPARE_H

// Field-by-field comparison of two expanded configurations, for the round
// trip of conformance test 21 and the loader's fuzz target: every header
// field, the file and instance tables, the fail-safe table, and each node's
// kind, style, text, verbatim flag, position, type, instance, entries and
// items, in node order.

#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"

#include <cstddef>
#include <string>

namespace scada::conf {

namespace compare_detail {

inline bool same_location(const Location& left, const Location& right) {
    return left.file == right.file && left.line == right.line &&
           left.column == right.column;
}

// "" if the tables of instances and files are equal, else which differs.
inline std::string table_difference(const ExpandedTree& left,
                                    const ExpandedTree& right) {
    if (left.instances.size() != right.instances.size()) {
        return "instance count";
    }
    for (std::size_t i = 0; i < left.instances.size(); ++i) {
        if (!same_location(left.instances[i], right.instances[i])) {
            return "instance " + std::to_string(i);
        }
    }
    const auto left_files = left.document.files();
    const auto right_files = right.document.files();
    if (left_files.size() != right_files.size()) {
        return "file count";
    }
    for (std::size_t i = 0; i < left_files.size(); ++i) {
        if (left_files[i] != right_files[i]) {
            return "file " + std::to_string(i);
        }
    }
    return {};
}

// "" if the children of `node` are the same in both, else what differs.
inline std::string children_difference(const Document& left,
                                       const Document& right, NodeId node) {
    if (left.entry_count(node) != right.entry_count(node)) {
        return "entry count";
    }
    if (left.kind(node) == NodeKind::MAP) {
        for (std::size_t i = 0; i < left.entry_count(node); ++i) {
            if (left.entries(node)[i].key != right.entries(node)[i].key ||
                left.entries(node)[i].value != right.entries(node)[i].value) {
                return "entry";
            }
        }
    } else if (left.kind(node) == NodeKind::SEQUENCE) {
        for (std::size_t i = 0; i < left.entry_count(node); ++i) {
            if (left.items(node)[i] != right.items(node)[i]) {
                return "item";
            }
        }
    }
    return {};
}

// "" if `node` is the same in both, else what differs.
inline std::string node_difference(const ExpandedTree& left,
                                   const ExpandedTree& right, NodeId node) {
    const Document& one = left.document;
    const Document& other = right.document;
    if (one.kind(node) != other.kind(node) ||
        one.style(node) != other.style(node) ||
        one.text(node) != other.text(node) ||
        one.verbatim(node) != other.verbatim(node)) {
        return "scalar";
    }
    const SourcePosition here = one.position(node);
    const SourcePosition there = other.position(node);
    if (here.file != there.file || here.line != there.line ||
        here.column != there.column) {
        return "position";
    }
    if (left.types.of(node) != right.types.of(node)) {
        return "type";
    }
    if (left.instance_of[node] != right.instance_of[node]) {
        return "instance";
    }
    return children_difference(one, other, node);
}

}  // namespace compare_detail

// "" if `left` and `right` are equal, else what differs first.
inline std::string config_difference(const ExpandedConfig& left,
                                     const ExpandedConfig& right) {
    if (left.process != right.process || left.writer != right.writer ||
        left.config_id != right.config_id ||
        left.config_hash != right.config_hash ||
        left.secrets != right.secrets) {
        return "header";
    }
    if (left.fail_safe != right.fail_safe) {
        return "fail_safe";
    }
    if (left.process_settings != right.process_settings) {
        return "process_settings";
    }
    if (std::string tables =
            compare_detail::table_difference(left.tree, right.tree);
        !tables.empty()) {
        return tables;
    }
    const Document& one = left.tree.document;
    const Document& other = right.tree.document;
    if (one.size() != other.size() || one.root() != other.root() ||
        left.tree.instance_of.size() != one.size() ||
        right.tree.instance_of.size() != other.size() ||
        left.tree.types.size() != right.tree.types.size()) {
        return "node count";
    }
    for (NodeId node = 0; node < one.size(); ++node) {
        if (const std::string differs =
                compare_detail::node_difference(left.tree, right.tree, node);
            !differs.empty()) {
            return "node " + std::to_string(node) + ": " + differs;
        }
    }
    return {};
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_EXPANDED_COMPARE_H
