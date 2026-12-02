#ifndef SCADA_CONFCTL_COMMIT_H
#define SCADA_CONFCTL_COMMIT_H

// What `scadactl config commit` decides before it asks (configuration
// schemas 13.4, 13.5; the review of slice 102d; decision D-210): which
// processes of the tag set this build does not install, and so are not
// waited for, and the kind of the apply.

#include "scada/common/status.h"
#include "scada/confstore/records.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

// The processes of 12.2 this build does not install (phase 2): the tag
// set has them, no executable runs them, and the observer does not wait
// for their reports (13.5, `not_installed`). `scada-tagd` is never among
// them.
inline constexpr std::array<std::string_view, 6> NOT_SHIPPED = {
    "alarm", "api", "audit", "cmd", "control", "hist"};

// Of `processes`, the tag set's, those this build does not install, in
// byte order, each once.
[[nodiscard]] std::vector<std::string> not_installed_of(
    std::span<const std::string> processes);

// The kind of the apply (13.5): a reload when the generation now current
// has the tag set's `config_hash`, a restart otherwise, and when there is
// no generation.
[[nodiscard]] confstore::ApplyKind kind_of(
    const std::optional<std::string>& generation_hash,
    std::string_view config_hash) noexcept;

// The code of a commit's failed call with `errno` `error`: a full disk or
// quota (ENOSPC, EDQUOT) and running out of memory or descriptors
// (ENOMEM, EMFILE, ENFILE) are RESOURCE_EXHAUSTED, so that a full disk
// refuses the commit as such ("no audit, no action"); anything else is
// IO_ERROR.
[[nodiscard]] StatusCode code_of_error(int error) noexcept;

// Whether `comment` gives no comment: empty, or only spaces and tabs (the
// review of PR 262). Such a comment refuses the commit.
[[nodiscard]] bool is_blank_comment(std::string_view comment) noexcept;

// Whether every checked process of `processes` (the expanded files' `io`
// and `drv-<protocol>`) has the build of its checker in `checked` (D-212):
// OK if so; INTERNAL otherwise, as a check that ran always has one, so a
// gap is root's own failure and the commit is refused.
[[nodiscard]] Status every_check_has_a_build(
    std::span<const std::string> processes,
    std::span<const confstore::CheckedBuild> checked);

// The observer's limit between `applied` and `late` for a restart (13.5):
// the tree's `generation_change_limit` in ns, to whole milliseconds; none
// for a tree with no expanded file (0), which keeps the observer's
// default.
[[nodiscard]] std::optional<std::chrono::milliseconds> restart_limit_of(
    std::int64_t generation_change_limit_ns) noexcept;

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_COMMIT_H
