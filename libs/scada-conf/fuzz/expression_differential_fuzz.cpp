// Fuzz target: the expression parser against its copy from before #253
// (D-296). The input is one expression, parsed by both in each of the three
// kinds: the same tree to the last field of every node, or the same error to
// the last byte of its message; and the same answer from the two word
// tables. Delete it with ../reference when the grammar of 5.6 next changes.

#include "scada/conf/expression.h"
#include "scada/conf/expression_reference.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>

namespace {

using scada::conf::ExpressionError;
using scada::conf::ExpressionKind;

void check(bool condition) {
    if (!condition) {
        std::abort();
    }
}

void check_same(const scada::conf::ExprNode& ours,
                const scada::conf::ExprNode& theirs) {
    check(ours.op == theirs.op);
    check(ours.column == theirs.column);
    check(ours.begin == theirs.begin && ours.end == theirs.end);
    check(ours.text == theirs.text);
    check(ours.integer == theirs.integer);
    // Bit for bit: a NaN or -0.0 must not compare equal by accident.
    check(std::bit_cast<std::uint64_t>(ours.real) ==
          std::bit_cast<std::uint64_t>(theirs.real));
    check(ours.children == theirs.children);
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    const std::string text(bytes.begin(), bytes.end());
    for (const ExpressionKind kind :
         {ExpressionKind::RUN_TIME, ExpressionKind::CONFIGURATION,
          ExpressionKind::FOR_VALUE}) {
        ExpressionError ours{.code = 1, .column = 2, .message = "unset"};
        ExpressionError theirs = ours;
        const std::optional<scada::conf::Expression> got =
            scada::conf::parse_expression(text, kind, ours);
        const std::optional<scada::conf::Expression> want =
            scada::conf::reference::parse_expression(text, kind, theirs);
        check(ours.code == theirs.code && ours.column == theirs.column &&
              ours.message == theirs.message);
        check(got.has_value() == want.has_value());
        if (got && want) {
            check(got->root == want->root);
            check(got->nodes.size() == want->nodes.size());
            for (std::size_t i = 0; i < got->nodes.size(); ++i) {
                check_same(got->nodes[i], want->nodes[i]);
            }
        }
    }
    check(scada::conf::is_reserved_word(text) ==
          scada::conf::reference::is_reserved_word(text));
    check(scada::conf::is_expression_function(text) ==
          scada::conf::reference::is_expression_function(text));
    return 0;
}
