// The expression parser against its copy from before #253 (D-296): for
// every input, the same tree to the last field of every node, or the same
// error to the last byte of its message, in each of the three kinds. The
// inputs: the expression fuzz target's corpus, every scalar of the
// conformance corpus, the expressions of the validation child's gate trees
// and a fixed-seed set of generated texts. Delete this test with
// reference/ when the grammar of 5.6 next changes.

#include "applies_to_tree.h"
#include "expand_cases.h"
#include "gate_tree_texts.h"
#include "health_patterns_tree.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expression.h"
#include "scada/conf/expression_reference.h"
#include "scada/conf/node.h"
#include "scada/conf/yaml.h"
#include "validation_child_cases.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr std::array<ExpressionKind, 3> KINDS = {ExpressionKind::RUN_TIME,
                                                 ExpressionKind::CONFIGURATION,
                                                 ExpressionKind::FOR_VALUE};

const char* kind_name(ExpressionKind kind) {
    switch (kind) {
        case ExpressionKind::RUN_TIME:
            return "run-time";
        case ExpressionKind::CONFIGURATION:
            return "configuration";
        case ExpressionKind::FOR_VALUE:
            return "for value";
    }
    return "?";
}

// The first field in which two nodes differ, or nothing.
std::optional<std::string> node_difference(const ExprNode& ours,
                                           const ExprNode& theirs) {
    if (ours.op != theirs.op) {
        return "op";
    }
    if (ours.column != theirs.column) {
        return "column";
    }
    if (ours.begin != theirs.begin || ours.end != theirs.end) {
        return "extent";
    }
    if (ours.text != theirs.text) {
        return "text";
    }
    if (ours.integer != theirs.integer) {
        return "integer";
    }
    // Bit for bit: a NaN or -0.0 must not compare equal by accident.
    if (std::bit_cast<std::uint64_t>(ours.real) !=
        std::bit_cast<std::uint64_t>(theirs.real)) {
        return "real";
    }
    if (ours.children != theirs.children) {
        return "children";
    }
    return std::nullopt;
}

// How the two parsers differ on `text` as `kind`, or nothing.
std::optional<std::string> difference(std::string_view text,
                                      ExpressionKind kind) {
    // The same starting error, so that one parser writing it where the
    // other does not is a difference too.
    ExpressionError ours{.code = 1, .column = 2, .message = "unset"};
    ExpressionError theirs = ours;
    const std::optional<Expression> got = parse_expression(text, kind, ours);
    const std::optional<Expression> want =
        reference::parse_expression(text, kind, theirs);
    if (ours.code != theirs.code || ours.column != theirs.column ||
        ours.message != theirs.message) {
        return "error " + std::to_string(ours.code) + " column " +
               std::to_string(ours.column) + " '" + ours.message + "', was " +
               std::to_string(theirs.code) + " column " +
               std::to_string(theirs.column) + " '" + theirs.message + "'";
    }
    if (got.has_value() != want.has_value()) {
        return got ? std::string("accepted, was refused")
                   : std::string("refused, was accepted");
    }
    if (!got || !want) {
        return std::nullopt;
    }
    if (got->root != want->root || got->nodes.size() != want->nodes.size()) {
        return "root or node count";
    }
    for (std::size_t i = 0; i < got->nodes.size(); ++i) {
        if (const std::optional<std::string> field =
                node_difference(got->nodes[i], want->nodes[i])) {
            return "node " + std::to_string(i) + ": " + *field;
        }
    }
    return std::nullopt;
}

// Checks `text` in every kind, and the two word tables on it.
void expect_same(std::string_view text) {
    for (const ExpressionKind kind : KINDS) {
        if (const std::optional<std::string> found = difference(text, kind)) {
            ADD_FAILURE() << kind_name(kind) << " " << quote_text(text) << ": "
                          << *found;
        }
    }
    EXPECT_EQ(is_reserved_word(text), reference::is_reserved_word(text))
        << quote_text(text);
    EXPECT_EQ(is_expression_function(text),
              reference::is_expression_function(text))
        << quote_text(text);
}

// The first `count` lines of `text`: a generator's shape without its size.
std::string first_lines(const std::string& text, std::size_t count) {
    std::size_t end = 0;
    for (std::size_t line = 0; line < count && end != std::string::npos;
         ++line) {
        end = text.find('\n', end == 0 ? 0 : end + 1);
    }
    return end == std::string::npos ? text : text.substr(0, end + 1);
}

// The bytes of the file at `path`, or "" if it cannot be read. Read by its
// size: an istreambuf_iterator gives GCC 13 a false -Wnull-dereference at
// -O2 (as in corpus_test.cpp).
std::string read_file(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    return input.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

// Every scalar of `content` parsed as YAML, keys among them, into `out`.
void add_scalars(std::string_view content, std::set<std::string>& out) {
    Diagnostics diagnostics;
    const std::optional<Document> document =
        parse_yaml(content, "file.yaml", diagnostics);
    if (!document) {
        return;
    }
    for (NodeId node = 0; node < document->size(); ++node) {
        if (document->kind(node) == NodeKind::SCALAR) {
            out.emplace(document->text(node));
        }
    }
}

TEST(ExpressionDifferential, FuzzCorpus) {
    std::size_t files = 0;
    for (const fs::directory_entry& entry :
         fs::directory_iterator(SCADA_CONF_EXPRESSION_FUZZ_CORPUS)) {
        if (entry.is_regular_file()) {
            expect_same(read_file(entry.path()));
            ++files;
        }
    }
    EXPECT_GE(files, 50U);
}

TEST(ExpressionDifferential, EveryScalarOfTheConformanceCorpus) {
    std::set<std::string> scalars;
    for (const char* const root :
         {SCADA_CONF_CORPUS_DIR, SCADA_CONF_CORPUS_BROKEN_DIR}) {
        for (const fs::directory_entry& entry :
             fs::recursive_directory_iterator(root)) {
            if (entry.is_regular_file() &&
                entry.path().extension() == ".yaml") {
                add_scalars(read_file(entry.path()), scalars);
            }
        }
    }
    EXPECT_GE(scalars.size(), 1000U);
    for (const std::string& scalar : scalars) {
        expect_same(scalar);
    }
}

// The expressions of the gate trees of D-205, from the gate test's own
// generators at small counts: the shapes, not the sizes.
TEST(ExpressionDifferential, TheGateTreesExpressions) {
    constexpr std::size_t FEW = 7;
    std::set<std::string> scalars;
    Files files = with_system(run_time_pattern_tags(FEW, FEW));
    files.emplace("templates/text.yaml", text_meter(FEW));
    files.emplace("templates/g1.yaml", g1_meter("meter_g", FEW, false));
    files.emplace("templates/g1_all.yaml", g1_meter("meter_k", FEW, true));
    files.emplace("templates/written.yaml",
                  first_lines(written_meter("meter_w"), FEW));
    files.emplace("templates/health.yaml",
                  health_patterns_meter(FEW, FEW, false));
    files.emplace("templates/served.yaml", served_patterns_meter(FEW));
    files.emplace("templates/applies.yaml", applies_to_meter(FEW, FEW));
    files.emplace("templates/late.yaml", late_patterns_meter(FEW));
    files.emplace("templates/last.yaml", last_match_meter(FEW, FEW));
    for (const auto& [path, content] : valid_tree()) {
        files.emplace("valid/" + path, content);
    }
    for (const auto& [path, content] : files) {
        add_scalars(content, scalars);
    }
    scalars.insert(virtual_text_expression());
    EXPECT_GE(scalars.size(), 100U);
    for (const std::string& scalar : scalars) {
        expect_same(scalar);
    }
}

// Pieces of the token grammar and its edges: every operator and near-miss,
// words in mixed case and as segments, every literal form at its range,
// characters other languages use, blanks beyond ASCII, a tab, broken UTF-8.
constexpr auto PIECES =
    std::to_array<std::string_view>({"**",
                                     "*",
                                     "<>",
                                     "<=",
                                     ">=",
                                     "<",
                                     ">",
                                     "=",
                                     "..",
                                     ".",
                                     "...",
                                     "(",
                                     ")",
                                     ",",
                                     "+",
                                     "-",
                                     "/",
                                     "!",
                                     "!=",
                                     "&",
                                     "|",
                                     "%",
                                     "==",
                                     "<>=",
                                     "**-",
                                     "#",
                                     "'",
                                     "\"",
                                     "and",
                                     "AND",
                                     "aNd",
                                     "or",
                                     "Or",
                                     "xor",
                                     "XOR",
                                     "not",
                                     "Not",
                                     "mod",
                                     "MOD",
                                     "div",
                                     "Div",
                                     "in",
                                     "IN",
                                     "true",
                                     "TRUE",
                                     "False",
                                     "good",
                                     "GOOD",
                                     "uncertain",
                                     "Uncertain",
                                     "bad",
                                     "BAD",
                                     "a.and",
                                     "AND.x",
                                     "x.OR",
                                     "a",
                                     "b",
                                     "n",
                                     "x_1",
                                     "_x",
                                     "a.b",
                                     "a.b.c",
                                     "a.1x",
                                     "a.",
                                     "1.a",
                                     "if",
                                     "IF",
                                     "limit",
                                     "min_of",
                                     "count_good",
                                     "Count_Good",
                                     "tag",
                                     "quality",
                                     "foo",
                                     "sqrt",
                                     "0",
                                     "00",
                                     "007",
                                     "1",
                                     "42",
                                     "0x",
                                     "0xFF",
                                     "0Xff",
                                     "0xg",
                                     "0x8000000000000000",
                                     "0x7FFFFFFFFFFFFFFF",
                                     "16#FF",
                                     "16#",
                                     "16#ffZ",
                                     "9223372036854775807",
                                     "9223372036854775808",
                                     "1.5",
                                     ".5",
                                     "1.",
                                     "1e5",
                                     "1E+5",
                                     "1e-5",
                                     "1e",
                                     "1.5.2",
                                     "1e400",
                                     "1e-400",
                                     "0.0e0",
                                     "1x",
                                     "T#5s",
                                     "t#5ms",
                                     "T#5S",
                                     "T#",
                                     "T#5",
                                     "T#05s",
                                     "T#1d",
                                     "T#2h",
                                     "T#3m",
                                     "T#9223372036854775807ms",
                                     "T#9223372036854775807s",
                                     "'a'",
                                     "'it''s'",
                                     "''''",
                                     "'x",
                                     "\"r.i*\"",
                                     "\"x",
                                     "\xC2\xA0",
                                     "\xE2\x80\x8B",
                                     "\xEF\xBB\xBF",
                                     "\xC3\xA9",
                                     "\xFF"});

constexpr auto SEPARATORS =
    std::to_array<std::string_view>({"", " ", " ", "  ", "\n", "\t"});

// A random token sequence: mostly refused, at every place of the grammar.
std::string soup(std::mt19937_64& random) {
    std::string text;
    const std::size_t count = 1 + (random() % 12);
    for (std::size_t i = 0; i < count; ++i) {
        text += SEPARATORS.at(random() % SEPARATORS.size());
        text += PIECES.at(random() % PIECES.size());
    }
    return text;
}

constexpr auto BINARY = std::to_array<std::string_view>(
    {" OR ", " XOR ", " AND ", " = ", " <> ", " < ", " <= ", " > ",
     " >= ", " + ", " - ", " * ", " / ", " DIV ", " MOD ", " ** ", " IN "});

constexpr auto LEAVES =
    std::to_array<std::string_view>({"1", "2.5", "T#5s", "'s'", "TRUE", "BAD",
                                     "a", "a.b", "x_1", "0x10", "n", "GOOD"});

// The shapes `grammar` picks from; a binary operator twice as often.
enum Shape : std::uint8_t {
    LEAF,
    PARENTHESES,
    UNARY,
    CALL,
    IN_RANGE,
    BINARY_OPERATOR,
    BINARY_AGAIN,
    SHAPES,
};

// A random expression from the grammar, accepted unless a kind refuses
// one of its parts.
// NOLINTNEXTLINE(misc-no-recursion): bounded by `depth`
std::string grammar(std::mt19937_64& random, int depth) {
    const std::uint64_t pick =
        depth > 0 ? random() % SHAPES : std::uint64_t{LEAF};
    switch (pick) {
        case PARENTHESES:
            return "(" + grammar(random, depth - 1) + ")";
        case UNARY:
            return std::string(random() % 2 == 0 ? "-" : "NOT ") +
                   grammar(random, depth - 1);
        case CALL:
            return "max(" + grammar(random, depth - 1) + ", " +
                   grammar(random, depth - 1) + ")";
        case IN_RANGE:
            return grammar(random, depth - 1) + " IN " +
                   grammar(random, depth - 1) + ".." +
                   grammar(random, depth - 1);
        case BINARY_OPERATOR:
        case BINARY_AGAIN:
            return grammar(random, depth - 1) +
                   std::string(BINARY.at(random() % BINARY.size())) +
                   grammar(random, depth - 1);
        default:
            return std::string(LEAVES.at(random() % LEAVES.size()));
    }
}

TEST(ExpressionDifferential, GeneratedTexts) {
    constexpr std::uint64_t SEED = 253;
    constexpr int SOUPS = 40000;
    constexpr int TREES = 20000;
    constexpr int TREE_DEPTH = 6;
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    for (int i = 0; i < SOUPS; ++i) {
        expect_same(soup(random));
    }
    for (int i = 0; i < TREES; ++i) {
        expect_same(grammar(random, TREE_DEPTH));
    }
}

// The edges of the two limits: depth around MAX_EXPRESSION_DEPTH, each way
// a level is entered, and length around MAX_EXPRESSION_BYTES.
TEST(ExpressionDifferential, TheLimitsEdges) {
    for (std::size_t depth = MAX_EXPRESSION_DEPTH - 2;
         depth <= MAX_EXPRESSION_DEPTH + 2; ++depth) {
        expect_same(std::string(depth, '(') + "1" + std::string(depth, ')'));
        std::string unary;
        std::string power = "2";
        for (std::size_t i = 0; i < depth; ++i) {
            unary += "-(";
            power += " ** 2";
        }
        expect_same(unary + "1" + std::string(depth, ')'));
        expect_same(power);
        std::string call;
        for (std::size_t i = 0; i < depth; ++i) {
            call += "abs(";
        }
        expect_same(call + "1" + std::string(depth, ')'));
    }
    for (const std::size_t size :
         {MAX_EXPRESSION_BYTES - 1, MAX_EXPRESSION_BYTES,
          MAX_EXPRESSION_BYTES + 1}) {
        std::string text = "1";
        while (text.size() + 4 <= size) {
            text += " + 1";
        }
        text += std::string(size - text.size(), ' ');
        expect_same(text);
        expect_same(std::string(size, 'a'));
        expect_same("'" + std::string(size - 2, 'x') + "'");
    }
}

}  // namespace
}  // namespace scada::conf
