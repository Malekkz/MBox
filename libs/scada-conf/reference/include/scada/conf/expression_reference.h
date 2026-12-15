// TEST ONLY: the expression parser as it was before #253, kept so that a
// test and a fuzz target can show the library's parser gives the same
// result for every input (D-296). Delete it, and its users, in the pull
// request that next changes the grammar of configuration schemas 5.6.

#ifndef SCADA_CONF_EXPRESSION_REFERENCE_H
#define SCADA_CONF_EXPRESSION_REFERENCE_H

#include "scada/conf/expression.h"

#include <optional>
#include <string_view>

namespace scada::conf::reference {

// The pre-#253 parse_expression: the same contract as
// scada::conf::parse_expression.
[[nodiscard]] std::optional<Expression> parse_expression(
    std::string_view text, ExpressionKind kind, ExpressionError& error);

// The pre-#253 is_reserved_word: the same contract as
// scada::conf::is_reserved_word.
[[nodiscard]] bool is_reserved_word(std::string_view name) noexcept;

// The pre-#253 is_expression_function: the same contract as
// scada::conf::is_expression_function.
[[nodiscard]] bool is_expression_function(std::string_view name) noexcept;

}  // namespace scada::conf::reference

#endif  // SCADA_CONF_EXPRESSION_REFERENCE_H
