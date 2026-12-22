// The name-pattern matcher against its copy from before #446 (D-326): for
// every pattern and name here, the same answer and the same step count
// (D-117 counts the steps as units of the pattern budgets). The cases are
// the fuzz target's seeds, the gate trees' pattern shapes, edge cases and
// generated pairs. Delete it with ../reference/src/name_pattern_reference.cpp.

#include "scada/conf/name_pattern.h"
#include "scada/conf/name_pattern_reference.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

// `pattern` against `name` by both matchers, each from a step count that
// is not 0, as the budgets call it with what was spent before.
::testing::AssertionResult same(std::string_view pattern,
                                std::string_view name) {
    constexpr std::uint64_t BEFORE = 1000;
    std::uint64_t ours = BEFORE;
    std::uint64_t theirs = BEFORE;
    const bool matched = matches_name_pattern(pattern, name, ours);
    const bool expected =
        reference::matches_name_pattern(pattern, name, theirs);
    if (matched != expected || ours != theirs ||
        matches_name_pattern(pattern, name) != expected) {
        return ::testing::AssertionFailure()
               << "pattern \"" << pattern << "\", name \"" << name
               << "\": matched " << matched << " (reference " << expected
               << "), steps " << ours - BEFORE << " (reference "
               << theirs - BEFORE << ")";
    }
    return ::testing::AssertionSuccess();
}

TEST(NamePatternDifferential, EdgeCases) {
    constexpr std::array<std::string_view, 34> TEXTS{
        "",     "*",    "**",    "***",  "?",     "??",    ".",
        "a",    "a*",   "*a",    "a**b", "*.*",   "**.**", "a.b",
        "a.*",  "*.b",  "a?b",   "?.?",  "a*b*c", "*a*a*", "a.b.c",
        "ab*",  "*ab",  "a*.*b", ".*",   "*.",    "?*?",   "*?*",
        "aaaa", "abab", "a*a*a", "***a", "a***",  "*****"};
    for (const std::string_view pattern : TEXTS) {
        for (const std::string_view name : TEXTS) {
            EXPECT_TRUE(same(pattern, name));
        }
    }
}

// The whole of the file at `path`, or empty if it cannot be read whole.
// Read by size, not through istreambuf_iterator, which GCC's
// -Wnull-dereference flags at -O2 (as in expression_differential_test.cpp).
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

// The run-time patterns' gate tree (D-117, D-205): `r.i` and up to 625
// `*`, over names `r.i<n>` and near misses.
TEST(NamePatternDifferential, TheRunTimePatternsShape) {
    constexpr std::size_t MOST_STARS = 625;
    constexpr std::size_t STRIDE = 13;
    for (std::size_t stars = 1; stars <= MOST_STARS; stars += STRIDE) {
        const std::string pattern = "r.i" + std::string(stars, '*');
        for (const std::string_view name :
             {"r.i0", "r.i9", "r.i44999", "r.j1", "r.i", "q.i1"}) {
            EXPECT_TRUE(same(pattern, name));
        }
    }
}

// The health rules' gate tree (D-120, D-204): `*`, 40 `a`, `b` and the
// rule's number, over points that match and nearly match.
TEST(NamePatternDifferential, TheHealthPatternsShape) {
    constexpr std::size_t RUN = 40;
    constexpr int RULES = 30;
    const std::string run(RUN, 'a');
    for (int rule = 0; rule < RULES; ++rule) {
        const std::string tail = "b" + std::to_string(rule);
        std::string pattern = "*";
        pattern += run;
        pattern += tail;
        std::string matching = run;
        matching += tail;
        std::string longer = "a";
        longer += matching;
        std::string twice = run;
        twice += run;
        std::string other = run;
        other += "c";
        for (const std::string& name :
             {matching, twice, other, std::string("p1"), longer}) {
            EXPECT_TRUE(same(pattern, name));
        }
    }
}

// The `applies_to` patterns of the gate trees: `p*`, `z*` and a name.
TEST(NamePatternDifferential, ThePrefixShapes) {
    for (const std::string_view pattern : {"p*", "z*", "zz"}) {
        for (const std::string_view name : {"p1", "p12345", "z", "zz", "h"}) {
            EXPECT_TRUE(same(pattern, name));
        }
    }
}

// Every seed of the fuzz target, split as the target splits it: the
// pattern before the first NUL byte, the name after it.
TEST(NamePatternDifferential, FuzzCorpus) {
    std::size_t files = 0;
    std::error_code error;
    for (const fs::directory_entry& entry :
         fs::directory_iterator(SCADA_CONF_NAME_PATTERN_FUZZ_CORPUS, error)) {
        const std::string text = read_file(entry.path());
        const std::size_t split = text.find('\0');
        const std::string_view whole(text);
        const std::string_view pattern = whole.substr(0, split);
        const std::string_view name = split == std::string_view::npos
                                          ? std::string_view()
                                          : whole.substr(split + 1);
        EXPECT_TRUE(same(pattern, name)) << entry.path();
        ++files;
    }
    ASSERT_FALSE(error) << error.message();
    EXPECT_GE(files, 10U);
}

// Fixed seed: patterns and names over `a`, `b`, `.`, `*` and `?`, so that
// names hold `*` and `?` too, which the matcher takes literally; runs of
// `*` are frequent.
TEST(NamePatternDifferential, GeneratedPairs) {
    constexpr std::string_view ALPHABET = "ab.*?";
    constexpr int PAIRS = 200000;
    constexpr std::size_t MAX_LENGTH = 24;
    constexpr int LONGEST_RUN = 4;
    constexpr std::uint64_t SEED = 446;
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    std::uniform_int_distribution<std::size_t> letter(0, ALPHABET.size() - 1);
    std::uniform_int_distribution<std::size_t> length(0, MAX_LENGTH);
    std::uniform_int_distribution<int> run(1, LONGEST_RUN);
    const auto text = [&]() {
        std::string out;
        const std::size_t size = length(random);
        while (out.size() < size) {
            const char next = ALPHABET[letter(random)];
            // A `*` comes in runs of 1 to 4.
            out.append(next == '*' ? static_cast<std::size_t>(run(random)) : 1,
                       next);
        }
        return out;
    };
    for (int i = 0; i < PAIRS; ++i) {
        const std::string pattern = text();
        const std::string name = text();
        ASSERT_TRUE(same(pattern, name));
    }
}

}  // namespace
}  // namespace scada::conf
