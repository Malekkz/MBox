#ifndef SCADA_CONF_SRC_POINT_RULES_H
#define SCADA_CONF_SRC_POINT_RULES_H

// Stage 5 on the keys of the points of the expanded tree that need no
// protocol's address rules (configuration schemas contract 4.6 to 4.9 and
// 5.3; decision D-120, slice 7d-1 of #100).

#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/references.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::conf {

// Checks every point of every device of `tree` (a device given twice,
// CF-303, once). Adds to `diagnostics`:
// - CF-611 for a read point's `max_age`, given or 3 times its poll group's
//   period, below its `update_period`;
// - CF-612 for a companion (`exponent_from`, `quality_from`,
//   `source_time_from`) or a health point that is not in the poll group of
//   the point that uses it, or is not read (`wo`);
// - CF-613 for a Modbus double point that is read, whose address is a
//   field or an integer, and that gives no `states`;
// - CF-614 for a `wo` point with `poll_group`, `alarms` or `logging` that
//   the point or an override gives, not a `defaults` map, and that is not
//   `none` or an empty list;
// - CF-616 for an identity check on a point that is not read;
// - CF-617 once per device when more than 16 health rules apply to one
//   point (D-204);
// - CF-618 for a device that uses a bit, a field or `bits` anywhere (its
//   points, health rules, identity checks) and has no `bit_order`, once;
// - CF-619 for an `rw` or `wo` point without `storage`;
// - CF-640 for `keep_last` (in `on_invalid` or an invalid value's
//   `action`) on a read point that gives no `max_age`.
// Each health rule's `applies_to` is resolved in full, each pattern against
// every point of the device; the patterns share a budget of matching work,
// those past it are not matched, and CF-113 refuses the tree.
// An error of a template's point is at its instance, with the template
// note, and one cause at many instances is one error (D-114). `files` are
// the files of the tree, for the templates of the instances.
// `pattern_work` bounds the matching of the health rules' patterns
// (`ExpandLimits::health_pattern_work`).
// The places in `names`, sorted, of the names `pattern` (2.5) matches, in
// order (D-204). Only the names that start with the pattern's literal
// prefix, the text before its first `*` or `?`, can match, so only they are
// compared: a binary search finds their range. Each name compared adds
// RUN_TIME_NAME_WORK and the matcher's steps to `work`; nothing if `work`
// reaches `limit` before a name is compared.
[[nodiscard]] std::optional<std::vector<std::size_t>> match_sorted_names(
    std::string_view pattern, std::span<const std::string_view> names,
    std::uint64_t& work, std::uint64_t limit);

void check_point_rules(const ExpandedTree& tree,
                       std::span<const CheckedFile> files,
                       Diagnostics& diagnostics,
                       std::uint64_t pattern_work = MAX_HEALTH_PATTERN_WORK);

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_POINT_RULES_H
