#ifndef SCADA_CONF_VALIDATION_CHILD_INTERNAL_H
#define SCADA_CONF_VALIDATION_CHILD_INTERNAL_H

// `validate_in_child` with the child's run replaced: the sanitizer builds
// run the child's code in-process (the review of 102c-5, Q5), and the tests
// of root's checks change what the child sends.

#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>

namespace scada::conf {

using ChildRunner = std::function<Result<confchild::ChildOutcome>(
    const confchild::ChildSpec&, const confchild::ChildTarget&)>;

// `validation_child_main` with stage 7's limits given: a test sends an
// over-limit tree through child mode without building one of 64 MiB.
[[nodiscard]] ChildExit validation_child_main_with(
    std::span<const std::string> arguments, int tree_fd, int out_fd,
    const ExpandedFileLimits& limits,
    const std::optional<ExpandedFileLimits>& second_pass_limits = std::nullopt);

[[nodiscard]] Result<ChildValidation> validate_in_child_with(
    const ChildValidationSetup& setup, const ChildRunner& run);
[[nodiscard]] Result<ChildValidation> validate_only_in_child_with(
    const ChildValidationSetup& setup, const std::filesystem::path& parent,
    const ChildRunner& run, const ValidatedFiles& with_files = {});

}  // namespace scada::conf

#endif  // SCADA_CONF_VALIDATION_CHILD_INTERNAL_H
