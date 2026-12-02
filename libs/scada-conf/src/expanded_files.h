#ifndef SCADA_CONF_SRC_EXPANDED_FILES_H
#define SCADA_CONF_SRC_EXPANDED_FILES_H

// The expanded files of a tree that stages 1 to 6 accepted: the first part
// of stage 7 (configuration schemas contract 13.1, 13.3; decision D-192).

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/references.h"
#include "scada/tag/tag_set.h"
#include "tag_names.h"

#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

// What the expanded files carry besides the configuration.
struct ExpandedHeader {
    std::string writer;
    std::string config_id;
    std::optional<std::string> config_hash;
};

// The authority of an area (7.1) as the expanded file carries it.
struct AreaAuthority {
    std::string local_blocks_auto;  // "true" or "false"
    std::string panel_input;        // a tag name, or empty
    std::string panel_active;       // "true" or "false", empty without input
    Location at;                    // the area's name in areas.yaml
};

using AreaAuthorities = std::map<std::string, AreaAuthority, std::less<>>;

// The authority of every area of `areas`, the Documents of areas.yaml,
// `local_blocks_auto` by its default (defaults.h) when the area does not
// give it. Fails closed with INTERNAL on a boolean other than `true` or
// `false`: validation refuses that tree, so the file is not written rather
// than written with a guess.
[[nodiscard]] Result<AreaAuthorities> area_authorities(
    std::span<const Document* const> areas);

// The authority entry of `output`, whose area is `area`. Fails closed with
// INTERNAL when `areas` has no such area (validation refuses it, CF-310):
// a default would let AUTO through a local panel.
[[nodiscard]] Result<OutputAuthority> output_authority(
    std::string output, std::string_view area, const AreaAuthorities& areas);

// The expanded configuration of each process that loads one: `io` and
// `drv-<protocol>` for each protocol with a channel in `tree`, by process
// name. A process gets the channels of its protocol and the outputs whose
// target is a point (or a bit) of one of them, with their fail-safe
// actions from `fail_safe_actions`, the one place that resolves them
// (#203), and their area authority from areas.yaml; the sources of its
// command queues from `queues`, the queues of the tag set (12.3); and its
// settings of system.yaml (13.3). Fails with INTERNAL on a defect: a node
// the copy cannot add.
[[nodiscard]] Result<std::vector<ExpandedConfig>> build_expanded_configs(
    const TagNames& tags, const ExpandedTree& tree,
    std::span<const CheckedFile> files,
    std::span<const scada::tag::QueueDefinition> queues,
    const ExpandedHeader& header);

// The expanded configurations of build_expanded_configs, one process at a
// time, so that only one is held (the validation child, the review of
// 102c-5): what every process shares is made once by `create`. It refers to
// `tags`, `tree`, `files`, `queues` and `header`, which outlive it.
class ExpandedBuilder {
public:
    [[nodiscard]] static Result<ExpandedBuilder> create(
        const TagNames& tags, const ExpandedTree& tree,
        std::span<const CheckedFile> files,
        std::span<const scada::tag::QueueDefinition> queues,
        const ExpandedHeader& header);

    // The processes that load an expanded file, in byte order.
    [[nodiscard]] const std::vector<std::string>& processes() const noexcept {
        return processes_;
    }
    // The configuration of `process`, one of `processes()`; as
    // build_expanded_configs gives it. When the text of its scalars alone
    // passes `max_text`, nothing is copied and the status is one that
    // `text_over_limit` recognises: its file would pass the limit.
    [[nodiscard]] Result<ExpandedConfig> build(
        std::string_view process,
        std::size_t max_text = std::numeric_limits<std::size_t>::max()) const;

private:
    struct Shared;
    explicit ExpandedBuilder(std::shared_ptr<const Shared> shared);

    std::shared_ptr<const Shared> shared_;
    std::vector<std::string> processes_;
};

// True if `status` is ExpandedBuilder::build's for a text over its limit.
[[nodiscard]] bool text_over_limit(const Status& status) noexcept;

// CF-1016 for a file of `process` over `limits.bytes`, as the writer gives
// it.
void refuse_text(std::string_view process, const ExpandedFileLimits& limits,
                 std::span<const CheckedFile> files, Diagnostics& diagnostics);

// Writes `config` and checks it against `limits`, as write_expanded_files
// does for each: the text, or nothing with CF-1016 in `diagnostics`.
[[nodiscard]] Result<std::optional<std::string>> write_expanded_file(
    const ExpandedConfig& config, const ExpandedFileLimits& limits,
    std::span<const CheckedFile> files, Diagnostics& diagnostics);

// Writes each of `configs` and checks it against `limits`: CF-1016 at
// system.yaml for a file over one, `process {name}: the expanded
// configuration has {n} {unit}, the limit is {limit}`, into `diagnostics`.
// The texts of the files within the limits, by process; INTERNAL if a
// config cannot be written, a defect.
struct ExpandedText {
    std::string process;
    std::string text;
};
[[nodiscard]] Result<std::vector<ExpandedText>> write_expanded_files(
    std::span<const ExpandedConfig> configs, const ExpandedFileLimits& limits,
    std::span<const CheckedFile> files, Diagnostics& diagnostics);

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_EXPANDED_FILES_H
