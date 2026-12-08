#ifndef SCADA_CONF_TESTS_POINT_LIMIT_TREE_H
#define SCADA_CONF_TESTS_POINT_LIMIT_TREE_H

// The tree of the point limit's tests (CF-414, contract 1.3; decision
// D-114): one device whose template repeats two points for each `n` of
// `range`. Shared by `limits_test.cpp` and `limits_past_test.cpp`, which
// are separate executables, each with its own time limit (#190).

#include "expand_cases.h"
#include "expanded_text.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace scada::conf {

// The files of the tree for `range`.
inline Files point_limit_files(std::string_view range) {
    return {{"templates/meter_a.yaml",
                    "template: meter_a\nprotocol: modbus\n"
                    "repeat:\n"
                    "  - for: { n: \"" +
                        std::string(range) +
                        "\" }\n"
                        "    points:\n"
                        // Registers 0 to 32,767 and 32,768 to 65,535 (CF-602,
                        // D-122).
                        "      - { name: \"a{n}\", address: { table: holding, "
                        "register: \"n - 1\", type: uint16 } }\n"
                        "      - { name: \"b{n}\", address: { table: holding, "
                        "register: \"n + 32767\", type: uint16 } }\n"},
                   {"drivers/modbus/line1.yaml", one_device()},
                   {"system.yaml",
                    std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n"}};
}

// The expanded points, or the errors, of the tree for `range`.
inline Lines point_limit_tree(std::string_view range) {
    return expand(point_limit_files(range));
}

// The number of expanded points of the tree for `range`; 0 if it has an
// error or no expanded tree. Counted, not listed: the limit's test needs
// only the count (#342).
inline std::size_t point_limit_count(std::string_view range) {
    const Result<Validation> validation = validated(point_limit_files(range));
    if (!validation.ok() || validation.value().report.error_count != 0 ||
        !validation.value().expanded) {
        return 0;
    }
    return count_points(*validation.value().expanded);
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_POINT_LIMIT_TREE_H
