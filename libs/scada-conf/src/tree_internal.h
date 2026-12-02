#ifndef SCADA_CONF_TREE_INTERNAL_H
#define SCADA_CONF_TREE_INTERNAL_H

// Stage 1 with a seam for tests: a tree that changes between the two passes
// of `digest_tree`.

#include "scada/common/result.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tree.h"

#include <functional>

namespace scada::conf {

// `digest_tree`, calling `between_passes` after the scan and before the
// second pass reads the files again, and handing that pass to `sink` if
// it is not null.
[[nodiscard]] Result<TreeDigest> digest_tree_with(
    int dir, Diagnostics& diagnostics, const ScanLimits& limits,
    const std::function<void()>& between_passes, TreeSink* sink = nullptr);

}  // namespace scada::conf

#endif  // SCADA_CONF_TREE_INTERNAL_H
