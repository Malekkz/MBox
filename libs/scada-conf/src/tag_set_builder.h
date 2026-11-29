#ifndef SCADA_CONF_SRC_TAG_SET_BUILDER_H
#define SCADA_CONF_SRC_TAG_SET_BUILDER_H

// Stage 6: the tag set of a tree (configuration schemas contract 12, 10.10;
// issue #101): the processes, owners and queues of 12.2 and 12.3, the tags
// of the tree of 12.4 and the generated tags of 12.5, and the map of
// generated names.

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/references.h"
#include "scada/conf/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "tag_names.h"

#include <cstdint>

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace scada::conf {

// What a test may change in stage 6: the short names, C() and T() of 12.3
// unless a test gives others, to make two names collide (conformance test
// 14); and the largest tag-set file, so that a test reaches the limit,
// which no valid tag set reaches (D-164).
struct StageSixHooks {
    std::function<std::string(std::string_view)> channel;
    std::function<std::string(std::string_view)> task;
    std::uint64_t file_limit = scada::tag::MAX_TAG_SET_JSON_BYTES;
};

// True if `process` has an owner of its own name, for the thread that
// writes `sys.proc.<process>.*`: every process, `tagd` included (12.3 of
// configuration schemas 0.8, D-162). The one place that answers it.
[[nodiscard]] bool has_process_owner(std::string_view process) noexcept;

// Builds the tag set of `tree`, whose stages 1 to 5 found no error and whose
// tags `tags` are complete, and adds to `diagnostics`, in the places of
// 10.10 (the tag's definition, the channel of an owner, system.yaml for the
// data plane settings):
// - CF-1002 for more devices than `limits.max_devices` or more channels than
//   `limits.max_channels`;
// - CF-1003 for an owner of more than 524,288 tags, or whose ring capacity,
//   computed or a channel's `change_ring_capacity`, is below twice its tags;
// - CF-1004 for an owner or queue name over 31 bytes;
// - CF-1005 for a service user the unit does not have, uid 0, a uid above
//   `scada::tag::MAX_UID`, or two processes with one uid; not offline;
// - CF-1006 for two channels, or two tasks, with one short name;
// - CF-1007, CF-1008 for more than 4,096 queues or 1,023 owners;
// - CF-1009 for a driver process that consumes more than 126 command queues;
// - CF-1010 for `heartbeat_check_ms` above 400 with a `retain_now` tag;
// - CF-1014 for a task named `cmd`;
// - CF-1011 for a refusal of `scada::tag::validate`, at system.yaml, made
//   only when none of the above was found, and for a tag set whose file
//   would be larger than the parser reads (320 MiB, `file_limit` of
//   `hooks`), a guard: no tag set `validate` accepts is that large.
// Returns the tag set, with its hash unless offline, or nothing when it
// added an error. Fails when a lookup of `users` fails.
[[nodiscard]] Result<std::optional<BuiltTagSet>> build_tag_set(
    const TagNames& tags, const ExpandedTree& tree,
    std::span<const CheckedFile> files, const Users& users,
    Diagnostics& diagnostics, const StageSixHooks& hooks = {});

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_TAG_SET_BUILDER_H
