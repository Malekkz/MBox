#ifndef SCADA_CONF_TESTS_GATE_TREE_TEXTS_H
#define SCADA_CONF_TESTS_GATE_TREE_TEXTS_H

// The templates and tags of the validation child's gate trees (D-114,
// D-117, D-205), shared by the gate test and by the expression parser's
// differential test (#253, D-296), which parses the same expressions.
// Invented names only.

#include "expand_cases.h"
#include "scada/conf/expression.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace scada::conf {

// The systems reviewer's template of PR 250 (D-114's measure): `points`
// points, each with 36 invalid values and a `high` alarm whose
// `suppress_when` is an expression of about 4,044 bytes.
inline std::string text_meter(std::size_t points) {
    constexpr int FIRST_VALUE = 1000;
    constexpr int VALUES = 36;
    constexpr std::size_t EXPRESSION_BYTES = 4040;
    std::string values = "[";
    for (int i = 0; i < VALUES; ++i) {
        values += (i == 0 ? "" : ", ") + std::to_string(FIRST_VALUE + i);
    }
    values += "]";
    std::string expression;
    while (expression.size() < EXPRESSION_BYTES) {
        expression +=
            (expression.empty() ? "" : " OR ") + std::string("(1 > 0)");
    }
    return "template: meter_a\nprotocol: modbus\nrepeat:\n"
           "  - for: { n: \"1.." +
           std::to_string(points) +
           "\" }\n"
           "    points:\n"
           "      - { name: \"a{n}\", invalid_values: " +
           values +
           ", address: { table: holding, register: \"n - 1\", type: "
           "uint16 }, alarms: [ { type: high, limit: 5, suppress_when: \"" +
           expression + "\", priority: high, area: ps1 } ] }\n";
}

inline Files with_system(Files files) {
    files.emplace("system.yaml",
                  std::string(SYSTEM) + "limits: { max_tags: 1000000 }\n");
    files.emplace("areas.yaml", "areas:\n  ps1: { description: Station }\n");
    return files;
}

// G1's template (D-114): a repeat over `values` values with a `when` of
// additions just under 4,096 bytes; true for every value with `keeps_all`,
// else for n = 1 only.
inline std::string g1_meter(std::string_view name, std::size_t values,
                            bool keeps_all) {
    constexpr std::string_view TERM = " + 1";
    constexpr std::size_t END_BYTES = 8;  // " < " and the sum
    std::string when = "n";
    std::size_t terms = 0;
    while (when.size() + TERM.size() + END_BYTES <= MAX_EXPRESSION_BYTES) {
        when += TERM;
        ++terms;
    }
    when += keeps_all ? std::string(" > 0") : " < " + std::to_string(terms + 2);
    return "template: " + std::string(name) +
           "\nprotocol: modbus\nrepeat:\n  - for: { n: \"1.." +
           std::to_string(values) + "\" }\n    when: \"" + when +
           "\"\n    points:\n      - { name: \"p{n}\", address: { table: "
           "holding, register: 1, type: uint16 } }\n";
}

// A template of 65,536 written points, `p0` and on.
inline std::string written_meter(std::string_view name) {
    constexpr std::size_t POINTS = 65536;
    std::string meter =
        "template: " + std::string(name) + "\nprotocol: modbus\npoints:\n";
    for (std::size_t point = 0; point < POINTS; ++point) {
        meter +=
            "  - { name: p" + std::to_string(point) +
            ", address: { table: holding, register: " + std::to_string(point) +
            ", type: uint16 } }\n";
    }
    return meter;
}

// The run-time patterns' tags: `tags` internal tags `r.i0` and on, and
// `patterns` virtual tags, the i-th reading `r.i` and i `*`.
inline Files run_time_pattern_tags(std::size_t tags, std::size_t patterns) {
    std::string internal = "tags:\n";
    for (std::size_t i = 0; i < tags; ++i) {
        internal += "  - { name: r.i" + std::to_string(i) +
                    ", type: internal, value_type: int64 }\n";
    }
    std::string virtuals = "tags:\n";
    for (std::size_t i = 1; i <= patterns; ++i) {
        virtuals += "  - { name: u.j" + std::to_string(i) +
                    R"x(, type: virtual, expr: "count_good(\"r.i)x" +
                    std::string(i, '*') + R"x(\")" })x" + "\n";
    }
    return {{"tags/r.yaml", internal}, {"tags/u.yaml", virtuals}};
}

// The expression of each virtual tag of the most text: just under
// MAX_EXPRESSION_BYTES of `(1 > 0)` joined by OR.
inline std::string virtual_text_expression() {
    constexpr std::string_view TERM = " OR (1 > 0)";
    std::string expression = "(1 > 0)";
    while (expression.size() + TERM.size() <= MAX_EXPRESSION_BYTES) {
        expression += TERM;
    }
    return expression;
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_GATE_TREE_TEXTS_H
