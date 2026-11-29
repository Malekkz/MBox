#include "scada/sim/tag_set.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/sim/layout.h"
#include "scada/sim/pattern.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace scada::sim {

namespace {

using scada::tag::OwnerDefinition;
using scada::tag::ProcessDefinition;
using scada::tag::TagDefinition;
using scada::tag::TagSet;

// The ring capacity of an owner with `tags` tags when none is given: the
// default of the contract, or the next power of two of twice the tags if
// that is more. A capacity beyond the contract's limit is left for
// `validate` to refuse.
std::uint32_t default_ring_capacity(std::uint64_t tags) {
    const std::uint64_t needed = std::bit_ceil(2 * tags);
    if (needed <= scada::tag::DEFAULT_CHANGE_RING_CAPACITY) {
        return scada::tag::DEFAULT_CHANGE_RING_CAPACITY;
    }
    // Tags are at most MAX_TAGS, so `needed` is at most 2^21.
    return static_cast<std::uint32_t>(needed);
}

}  // namespace

Result<TagSet> make_tag_set(const TagSetOptions& options, std::string& detail) {
    const Layout& layout = options.layout;
    if (const Status checked = check_layout(layout, detail); !checked.ok()) {
        return checked;
    }
    TagSet tag_set;
    tag_set.heartbeat_check_ms = options.heartbeat_check_ms;
    tag_set.processes.push_back(
        ProcessDefinition{.name = "tagd",
                          .uid = options.tagd_uid,
                          .heartbeat_timeout_ms = options.heartbeat_timeout_ms,
                          .realtime = false});
    for (std::uint32_t process = 0; process < layout.processes; ++process) {
        tag_set.processes.push_back(ProcessDefinition{
            .name = process_name(layout, process),
            .uid = options.uid,
            .heartbeat_timeout_ms = options.heartbeat_timeout_ms,
            .realtime = false});
    }
    for (const std::string& reader : options.readers) {
        tag_set.processes.push_back(ProcessDefinition{
            .name = reader,
            .uid = options.uid,
            .heartbeat_timeout_ms = options.heartbeat_timeout_ms,
            .realtime = false});
    }
    tag_set.owners.reserve(layout.owners);
    // In range: tags is at most MAX_TAGS.
    tag_set.tags.reserve(static_cast<std::size_t>(layout.tags));
    for (std::uint32_t owner = 0; owner < layout.owners; ++owner) {
        const std::uint64_t tags = tags_of_owner(layout, owner);
        const std::string owner_text = owner_name(layout, owner);
        tag_set.owners.push_back(OwnerDefinition{
            .name = owner_text,
            .process = process_name(layout, process_of_owner(layout, owner)),
            .change_ring_capacity = options.ring_capacity != 0
                                        ? options.ring_capacity
                                        : default_ring_capacity(tags)});
        for (std::uint64_t tag = 0; tag < tags; ++tag) {
            tag_set.tags.push_back(
                TagDefinition{.name = owner_text + ".t" + std::to_string(tag),
                              .owner = owner_text,
                              .type = tag_type(pattern_of(layout, tag)),
                              .retain = false,
                              .writable_by_command = false,
                              .retain_now = false});
        }
    }
    if (const Status valid = scada::tag::validate(tag_set, detail);
        !valid.ok()) {
        return valid;
    }
    return tag_set;
}

std::string tag_set_json(const TagSet& tag_set) {
    std::string detail;
    Result<std::string> text = scada::tag::write_tag_set_json(tag_set, detail);
    // The precondition: `tag_set` passed `validate`. A tag set that the
    // simulator can make fits the size limit.
    return text.ok() ? std::move(text).value() : std::string();
}

}  // namespace scada::sim
