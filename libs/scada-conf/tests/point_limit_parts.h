#ifndef SCADA_CONF_TESTS_POINT_LIMIT_PARTS_H
#define SCADA_CONF_TESTS_POINT_LIMIT_PARTS_H

// The point limit's tree validated with parts of the chain left out
// (TestSkips, #342, decision D-267): under ThreadSanitizer the whole chain
// at 65,536 points takes about 40 s of a 60 s limit, so it runs there in
// three parts, each a binary of its own, that together cover every stage at
// the limit. The whole chain stays in limits_test.cpp, in every other
// build.

#include "expanded_text.h"
#include "point_limit_tree.h"
#include "validate_internal.h"

#include "scada/common/result.h"
#include "scada/conf/schema.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string_view>

namespace scada::conf {

// What the validation of the tree for `range` gave, with `skips`.
struct PointLimitRun {
    bool validated = false;  // the call returned a validation
    std::size_t errors = 0;
    std::size_t points = 0;  // of the expanded tree
    bool tag_set = false;
    std::size_t expanded_files = 0;
    TestStageWork work;  // what the checkers TestSkips names did
};

inline PointLimitRun run_point_limit(std::string_view range,
                                     const TestSkips& skips) {
    PointLimitRun run;
    const std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-limit-part-");
    if (!temp) {
        return run;
    }
    for (const auto& [path, content] : point_limit_files(range)) {
        const std::filesystem::path full = temp->path() / path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
        if (!out.good()) {
            return run;
        }
    }
    StageSevenHooks stage7;
    stage7.test_skips = skips;
    stage7.test_work = &run.work;
    const Result<Validation> validation =
        validate_and_expand_with(temp->path(), Users::offline(), {}, {},
                                 SchemaSet::builtin(), {}, stage7);
    if (!validation.ok()) {
        return run;
    }
    const Validation& result = validation.value();
    run.validated = true;
    run.errors = result.report.error_count;
    if (result.expanded.has_value()) {
        run.points = count_points(*result.expanded);
    }
    run.tag_set = result.tag_set.has_value();
    run.expanded_files = result.expanded_files.size();
    return run;
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_POINT_LIMIT_PARTS_H
