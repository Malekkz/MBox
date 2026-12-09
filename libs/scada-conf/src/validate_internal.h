#ifndef SCADA_CONF_SRC_VALIDATE_INTERNAL_H
#define SCADA_CONF_SRC_VALIDATE_INTERNAL_H

// `validate_and_expand` with the schema set that stage 5 reads a computed
// value's rules from, so that a test can reach the INTERNAL failure that the
// built-in schemas never give (item 5 of the delta review of #149).

#include "scada/common/result.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/conf/validate.h"
#include "tag_set_builder.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace scada::conf {

// What a test may change in stage 7 (D-192): the limits of an expanded
// file, so that a test reaches them; the writer's name, fixed so that a
// file can be pinned; and whether the configurations themselves are kept
// beside their texts, for the round trip of conformance test 21.
// Tests only (#342, D-267): parts of the chain left out, so that the test
// of a limit can run under a sanitizer in parts that together cover the
// whole chain. This header is not installed, and no caller in the library
// or a service sets them: every one passes the default.
struct TestSkips {
    // Stage 5's checkers that only add diagnostics, in two groups: the
    // merged points; and the tag, point, Modbus, channel, output and task
    // rules. The tag collection, the run-time expressions and the tag
    // references always run, as stage 6 needs what they find.
    bool merged_points = false;
    bool stage5_rules = false;
    // Stages 6 and 7.
    bool stages_6_and_7 = false;
};

// What the checkers that TestSkips can leave out did, so that a test of one
// part proves its own stage ran and a wrongly set skip fails it (#342,
// D-267). Zero for a checker that did not run.
struct TestStageWork {
    std::size_t merged_points = 0;  // points check_merged_points walked
    std::size_t rule_points = 0;    // points check_point_rules checked
};

struct StageSevenHooks {
    // Tests only, see TestSkips and TestStageWork.
    TestSkips test_skips;
    TestStageWork* test_work = nullptr;
    ExpandedFileLimits limits;
    std::string writer = std::string(EXPANDED_WRITER);
    std::vector<ExpandedConfig>* keep = nullptr;
    // The validation child (13.1; the review of 102c-5): when `on_file` is
    // set, no expanded file is kept and at most one is held. Each process's
    // file is built and written once to check its limits (CF-1016) and let
    // go. If none fails, the tree is accepted, as nothing after stage 7
    // gives an error: `before_files` is called with the validation, whose
    // tag set and config_id are then complete, and each file is built and
    // written again, in byte order of the process, and handed to `on_file`.
    // An error from either fails the validation. `Validation::expanded_files`
    // stays empty.
    std::function<Status(const Validation&)> before_files;
    std::function<Status(ExpandedFile&&)> on_file;
    // The limits of the second pass, if not `limits`: a test of the guard
    // for a file that passed its limits in the first pass and not in the
    // second, which the same input never gives.
    std::optional<ExpandedFileLimits> second_pass_limits;
};

// Where stage 1 reads the tree: a path, or a directory descriptor that
// stays the caller's (the validation child, configuration schemas 13.1).
struct TreeSource {
    const std::filesystem::path* path = nullptr;
    int dir = -1;
};

// As `validate_and_expand`; the checks of a merged point find the rules of
// a computed value in `stage5_schemas` (stage 3 always reads the built-in
// set), stage 6 makes short names with `hooks`, and stage 7 follows
// `stage7`.
[[nodiscard]] Result<Validation> validate_and_expand_with(
    const std::filesystem::path& root, const Users& users,
    const ScanLimits& limits, const ExpandLimits& expand_limits,
    const SchemaSet& stage5_schemas, const StageSixHooks& hooks = {},
    const StageSevenHooks& stage7 = {});
[[nodiscard]] Result<Validation> validate_and_expand_with(
    const TreeSource& source, const Users& users, const ScanLimits& limits,
    const ExpandLimits& expand_limits, const SchemaSet& stage5_schemas,
    const StageSixHooks& hooks = {}, const StageSevenHooks& stage7 = {});

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_VALIDATE_INTERNAL_H
