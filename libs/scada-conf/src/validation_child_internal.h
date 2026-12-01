#ifndef SCADA_CONF_VALIDATION_CHILD_INTERNAL_H
#define SCADA_CONF_VALIDATION_CHILD_INTERNAL_H

// `validate_in_child` with the child's run replaced: the sanitizer builds
// run the child's code in-process (the review of 102c-5, Q5), and the tests
// of root's checks change what the child sends.

#include "scada/common/result.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"

#include <filesystem>
#include <functional>

namespace scada::conf {

using ChildRunner = std::function<Result<confchild::ChildOutcome>(
    const confchild::ChildSpec&, const confchild::ChildTarget&)>;

[[nodiscard]] Result<ChildValidation> validate_in_child_with(
    const ChildValidationSetup& setup, const ChildRunner& run);
[[nodiscard]] Result<ChildValidation> validate_only_in_child_with(
    const ChildValidationSetup& setup, const std::filesystem::path& parent,
    const ChildRunner& run);

}  // namespace scada::conf

#endif  // SCADA_CONF_VALIDATION_CHILD_INTERNAL_H
