// The helpers of an expanded tree that a reader of the tree needs without
// the expansion itself (expand.h): a driver places its errors with them,
// and so links this file and not expand.cpp, which brings the expression
// language and the template machinery (D-185, the link test of 8a-3b).

#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace scada::conf {

Diagnostic expanded_diagnostic(const ExpandedTree& tree, std::uint16_t code,
                               NodeId node, std::string message,
                               std::string detail) {
    Diagnostic diagnostic{.severity = Severity::ERROR,
                          .code = code,
                          .location = tree.document.location(node),
                          .message = std::move(message),
                          .notes = {}};
    const std::uint32_t instance = node < tree.instance_of.size()
                                       ? tree.instance_of[node]
                                       : ExpandedTree::NO_INSTANCE;
    if (instance == ExpandedTree::NO_INSTANCE ||
        instance >= tree.instances.size() ||
        tree.instances[instance].file == diagnostic.location.file) {
        return diagnostic;
    }
    diagnostic.notes.push_back(
        Diagnostic::Note{.kind = "template",
                         .location = std::move(diagnostic.location),
                         .detail = std::move(detail)});
    diagnostic.location = tree.instances[instance];
    return diagnostic;
}

bool from_defaults(const ExpandedTree& tree, NodeId key) {
    return std::binary_search(tree.from_defaults.begin(),
                              tree.from_defaults.end(), key);
}

bool written_in_instance(const ExpandedTree& tree, NodeId node) {
    // A work list rather than recursion: the depth of a tree is the
    // parser's to bound, not this check's.
    const Document& document = tree.document;
    std::vector<NodeId> pending{node};
    while (!pending.empty()) {
        const NodeId next = pending.back();
        pending.pop_back();
        const std::uint32_t instance = next < tree.instance_of.size()
                                           ? tree.instance_of[next]
                                           : ExpandedTree::NO_INSTANCE;
        if (instance < tree.instances.size() &&
            document.location(next).file == tree.instances[instance].file) {
            return true;
        }
        if (document.kind(next) == NodeKind::MAP) {
            for (const Entry& entry : document.entries(next)) {
                pending.push_back(entry.key);
                pending.push_back(entry.value);
            }
        } else if (document.kind(next) == NodeKind::SEQUENCE) {
            const auto items = document.items(next);
            pending.insert(pending.end(), items.begin(), items.end());
        }
    }
    return false;
}

}  // namespace scada::conf
