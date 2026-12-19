// The line differences of `scadactl config diff` (D-299): the text check,
// the split into lines, Myers' script against a reference LCS, the bound on
// changed lines, and the hunks as a unified diff shows them.

#include "scada/confctl/line_diff.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {
namespace {

TEST(IsText, PrintableUtf8TabsAndLineEndsAreText) {
    EXPECT_TRUE(is_text(""));
    EXPECT_TRUE(is_text("unit: { id: a }\n\tx: 1\r\n"));
    EXPECT_TRUE(is_text("caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"));
}

TEST(IsText, ControlsAndBrokenUtf8AreNot) {
    using namespace std::string_view_literals;
    EXPECT_FALSE(is_text("a\0b"sv));
    EXPECT_FALSE(is_text("\x1B[31mred"));
    EXPECT_FALSE(is_text("\x7F"));
    EXPECT_FALSE(is_text("\xC2\x9B"));          // C1 CSI
    EXPECT_FALSE(is_text("\xC3"));              // cut short
    EXPECT_FALSE(is_text("\xC0\xAF"));          // overlong
    EXPECT_FALSE(is_text("\xED\xA0\x80"));      // surrogate
    EXPECT_FALSE(is_text("\xF4\x90\x80\x80"));  // above U+10FFFF
    EXPECT_FALSE(is_text("\xFF"));
}

TEST(LineEndsOnly, OnlyCrLfAgainstLf) {
    EXPECT_TRUE(line_ends_only("a\r\nb\r\n", "a\nb\n"));
    EXPECT_FALSE(line_ends_only("a\nb\n", "a\nb\n"));
    EXPECT_FALSE(line_ends_only("a\r\nb\r\n", "a\nc\n"));
    EXPECT_FALSE(line_ends_only("a\rb\n", "ab\n"));
}

TEST(SplitLines, EachLineKeepsItsLineFeed) {
    EXPECT_TRUE(split_lines("").empty());
    EXPECT_EQ(split_lines("a\nb\n"),
              (std::vector<std::string_view>{"a\n", "b\n"}));
    EXPECT_EQ(split_lines("a\nb"), (std::vector<std::string_view>{"a\n", "b"}));
    EXPECT_EQ(split_lines("\n\n"), (std::vector<std::string_view>{"\n", "\n"}));
}

using Lines = std::vector<std::string_view>;

constexpr std::size_t SMALL_BOUND = 10;
constexpr std::size_t CONTEXT = 3;

// The length of a longest common subsequence, by dynamic programming.
std::size_t lcs(std::span<const std::string_view> old_lines,
                std::span<const std::string_view> new_lines) {
    std::vector<std::vector<std::size_t>> table(
        old_lines.size() + 1,
        std::vector<std::size_t>(new_lines.size() + 1, 0));
    for (std::size_t row = 1; row <= old_lines.size(); ++row) {
        for (std::size_t col = 1; col <= new_lines.size(); ++col) {
            table[row][col] =
                old_lines[row - 1] == new_lines[col - 1]
                    ? table[row - 1][col - 1] + 1
                    : std::max(table[row - 1][col], table[row][col - 1]);
        }
    }
    return table[old_lines.size()][new_lines.size()];
}

// What is wrong with `script` as the changes from `old_lines` to
// `new_lines`, the lines between them kept: a change out of order or past
// its side, a kept line that differs, or a result that is not `new_lines`.
// Empty if it is valid.
std::string script_problem(std::span<const Edit> script,
                           std::span<const std::string_view> old_lines,
                           std::span<const std::string_view> new_lines) {
    std::size_t old_at = 0;
    std::size_t new_at = 0;
    Lines made;
    // Keeps lines up to the old line `old_until`; false if they differ or
    // the new side has fewer.
    const auto keep_until = [&](std::size_t old_until) {
        for (; old_at < old_until; ++old_at, ++new_at) {
            if (new_at >= new_lines.size() ||
                old_lines[old_at] != new_lines[new_at]) {
                return false;
            }
            made.push_back(new_lines[new_at]);
        }
        return true;
    };
    for (const Edit& edit : script) {
        if (edit.kind == EditKind::KEEP || edit.old_index < old_at ||
            edit.new_index < new_at ||
            edit.old_index - old_at != edit.new_index - new_at) {
            return "a change out of order";
        }
        if (!keep_until(edit.old_index)) {
            return "a kept line that differs";
        }
        if (edit.kind == EditKind::REMOVE) {
            if (old_at >= old_lines.size()) {
                return "a change past the old lines";
            }
            ++old_at;
        } else {
            if (new_at >= new_lines.size()) {
                return "a change past the new lines";
            }
            made.push_back(new_lines[new_at++]);
        }
    }
    if (old_lines.size() - old_at != new_lines.size() - new_at ||
        !keep_until(old_lines.size()) ||
        made != Lines(new_lines.begin(), new_lines.end())) {
        return "the script does not give the new lines";
    }
    return {};
}

// Up to `most` lines drawn from the first `letters` of the alphabet.
Lines random_lines(std::mt19937_64& random, std::size_t most,
                   std::size_t letters) {
    static constexpr std::array<std::string_view, 4> ALPHABET = {"a\n", "b\n",
                                                                 "c\n", "d"};
    Lines drawn(random() % (most + 1));
    for (std::string_view& line : drawn) {
        line = ALPHABET.at(random() % letters);
    }
    return drawn;
}

// What is wrong with the script of one case against the reference LCS:
// none, not valid, not shortest, or found under a bound below its length.
std::string case_problem(const Lines& old_lines, const Lines& new_lines) {
    const std::size_t shortest =
        old_lines.size() + new_lines.size() - (2 * lcs(old_lines, new_lines));
    const std::optional<std::vector<Edit>> script =
        diff_lines(old_lines, new_lines, shortest);
    if (!script.has_value()) {
        return "refused at the length of the shortest script";
    }
    const std::vector<Edit> steps = script.value_or(std::vector<Edit>{});
    if (std::string problem = script_problem(steps, old_lines, new_lines);
        !problem.empty()) {
        return problem;
    }
    if (change_count(steps) != shortest) {
        return "not a shortest script";
    }
    if (shortest > 0 && diff_lines(old_lines, new_lines, shortest - 1)) {
        return "found under a bound below its length";
    }
    return {};
}

// Against the reference LCS on random small inputs: every script is valid
// and shortest, and the bound is exact (D changes pass with D, not D - 1).
TEST(DiffLines, ShortestValidScriptAgainstAReferenceLcs) {
    constexpr std::uint64_t SEED = 278;
    constexpr int CASES = 3000;
    constexpr std::size_t MOST_LINES = 14;
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    for (int test = 0; test < CASES; ++test) {
        // Three letters most of the time, all four now and then.
        const std::size_t letters = (random() % 4 == 0) ? 4 : 3;
        const Lines old_lines = random_lines(random, MOST_LINES, letters);
        const Lines new_lines = random_lines(random, MOST_LINES, letters);
        EXPECT_EQ(case_problem(old_lines, new_lines), "") << "case " << test;
    }
}

Lines views(const std::vector<std::string>& lines) {
    return {lines.begin(), lines.end()};
}

// The bound of D-299, 2,000 changed lines: exactly 2,000 pass, 2,001 do
// not, and the work stops there on a much larger difference.
TEST(DiffLines, TheBoundOfChangedLines) {
    constexpr std::size_t BOUND = 2000;
    constexpr std::size_t HALF = BOUND / 2;
    constexpr std::size_t BIG = 100'000;
    std::vector<std::string> old_text;
    std::vector<std::string> new_text;
    for (std::size_t line = 0; line < HALF; ++line) {
        old_text.push_back("old " + std::to_string(line) + "\n");
        new_text.push_back("new " + std::to_string(line) + "\n");
    }
    // 1,000 removed and 1,000 added: 2,000.
    EXPECT_TRUE(diff_lines(views(old_text), views(new_text), BOUND));
    new_text.emplace_back("one more\n");
    EXPECT_FALSE(diff_lines(views(old_text), views(new_text), BOUND));
    // 100,000 lines each side, all different: refused at the bound.
    std::vector<std::string> big_old;
    std::vector<std::string> big_new;
    for (std::size_t line = 0; line < BIG; ++line) {
        big_old.push_back("x" + std::to_string(line) + "\n");
        big_new.push_back("y" + std::to_string(line) + "\n");
    }
    EXPECT_FALSE(diff_lines(views(big_old), views(big_new), BOUND));
}

// 300 lines of "a" and "b" in turn, and the same in a period of three.
std::vector<std::string> budget_lines(std::size_t period) {
    constexpr std::size_t LINES = 300;
    std::vector<std::string> text;
    for (std::size_t line = 0; line < LINES; ++line) {
        text.emplace_back(line % period == 0 ? "a\n" : "b\n");
    }
    return text;
}

constexpr std::size_t BUDGET_BOUND = 2000;

// The units the pair of `budget_lines` uses.
std::uint64_t units_used() {
    constexpr std::uint64_t PLENTY = 1'000'000'000;
    const std::vector<std::string> old_text = budget_lines(2);
    const std::vector<std::string> new_text = budget_lines(3);
    WorkBudget plenty{.remaining = PLENTY};
    const bool found =
        diff_lines(views(old_text), views(new_text), BUDGET_BOUND, plenty)
            .has_value();
    return found && !plenty.spent ? PLENTY - plenty.remaining : 0;
}

// The work budget is exact: a pair passes with the units it uses, giving
// the script it gives without a budget.
TEST(DiffLines, TheWorkBudgetIsExact) {
    const std::vector<std::string> old_text = budget_lines(2);
    const std::vector<std::string> new_text = budget_lines(3);
    const std::uint64_t used = units_used();
    ASSERT_GT(used, 0U);
    WorkBudget exact{.remaining = used};
    EXPECT_EQ(diff_lines(views(old_text), views(new_text), BUDGET_BOUND, exact),
              diff_lines(views(old_text), views(new_text), BUDGET_BOUND));
    EXPECT_EQ(exact.remaining, 0U);
    EXPECT_FALSE(exact.spent);
}

// One unit short, the pair stops, and a spent budget gives nothing to a
// later pair, even one that needs no work.
TEST(DiffLines, AShortBudgetStopsAndStaysSpent) {
    const std::vector<std::string> old_text = budget_lines(2);
    const std::vector<std::string> new_text = budget_lines(3);
    const std::uint64_t used = units_used();
    ASSERT_GT(used, 0U);
    WorkBudget short_by_one{.remaining = used - 1};
    EXPECT_FALSE(diff_lines(views(old_text), views(new_text), BUDGET_BOUND,
                            short_by_one));
    EXPECT_TRUE(short_by_one.spent);
    EXPECT_FALSE(diff_lines(views(old_text), views(old_text), BUDGET_BOUND,
                            short_by_one));
}

// The hunks of `old_lines` against `new_lines`, within a small bound.
std::vector<Hunk> hunks_of(const Lines& old_lines, const Lines& new_lines) {
    const std::optional<std::vector<Edit>> script =
        diff_lines(old_lines, new_lines, SMALL_BOUND);
    EXPECT_TRUE(script.has_value());
    return make_hunks(script.value_or(std::vector<Edit>{}), CONTEXT,
                      old_lines.size());
}

TEST(Hunks, ContextAndTheStartsOfAUnifiedDiff) {
    const Lines old_lines = split_lines("1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n");
    const Lines new_lines = split_lines("1\n2\n3\n4\nfive\n6\n7\n8\n9\n10\n");
    const std::vector<Hunk> hunks = hunks_of(old_lines, new_lines);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunks[0].old_start, 2U);
    EXPECT_EQ(hunks[0].old_count, 7U);
    EXPECT_EQ(hunks[0].new_start, 2U);
    EXPECT_EQ(hunks[0].new_count, 7U);
    EXPECT_EQ(hunk_lines(hunks[0], old_lines, new_lines),
              (std::vector<std::string>{" 2", " 3", " 4", "-5", "+five", " 6",
                                        " 7", " 8"}));
}

TEST(Hunks, ChangesFarApartAreTwoHunks) {
    constexpr int LINES = 20;
    std::string old_text;
    for (int line = 1; line <= LINES; ++line) {
        old_text += std::to_string(line) + "\n";
    }
    std::string new_text = old_text;
    new_text.replace(0, 2, "one\n");                     // line 1
    new_text.replace(new_text.size() - 3, 2, "twenty");  // line 20
    const std::vector<Hunk> hunks =
        hunks_of(split_lines(old_text), split_lines(new_text));
    ASSERT_EQ(hunks.size(), 2U);
    EXPECT_EQ(hunks[0].old_start, 1U);
    EXPECT_EQ(hunks[1].old_start, 17U);
}

TEST(Hunks, AnAddedFileStartsAtLineZero) {
    const std::vector<Hunk> hunks = hunks_of({}, split_lines("x\ny\n"));
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunks[0].old_start, 0U);
    EXPECT_EQ(hunks[0].old_count, 0U);
    EXPECT_EQ(hunks[0].new_start, 1U);
    EXPECT_EQ(hunks[0].new_count, 2U);
}

TEST(Hunks, NoNewlineAtTheEndAndCarriageReturnsShown) {
    const Lines old_lines = split_lines("a\r\nb");
    const Lines new_lines = split_lines("a\r\nc\n");
    const std::vector<Hunk> hunks = hunks_of(old_lines, new_lines);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunk_lines(hunks[0], old_lines, new_lines),
              (std::vector<std::string>{" a^M", "-b",
                                        "\\ No newline at end of file", "+c"}));
    EXPECT_EQ(hunk_lines_raw(hunks[0], old_lines, new_lines),
              (std::vector<std::string>{" a\r", "-b",
                                        "\\ No newline at end of file", "+c"}));
}

// A right-to-left override (U+202E) and a zero-width space (U+200B) are
// escaped as diagnostics escape them (D-110); the raw lines keep them for
// the JSON writer, and a file holding them stays text.
TEST(Hunks, InvisibleAndReorderingCharactersAreEscaped) {
    const std::string override_line =
        "id: \xE2\x80\xAE"
        "evil\n";
    const std::string zero_width =
        "name: a\xE2\x80\x8B"
        "b\n";
    const Lines old_lines = split_lines("id: x\nname: ab\n");
    const std::string new_text = override_line + zero_width;
    const Lines new_lines = split_lines(new_text);
    EXPECT_TRUE(is_text(new_text));
    const std::vector<Hunk> hunks = hunks_of(old_lines, new_lines);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(
        hunk_lines(hunks[0], old_lines, new_lines),
        (std::vector<std::string>{"-id: x", "-name: ab", "+id: \\u202Eevil",
                                  "+name: a\\u200Bb"}));
    // The raw lines end where the test's own text came from, so that no
    // override stands in the source.
    EXPECT_EQ(
        hunk_lines_raw(hunks[0], old_lines, new_lines),
        (std::vector<std::string>{
            "-id: x", "-name: ab",
            "+" + std::string(new_lines[0].substr(0, new_lines[0].size() - 1)),
            "+" +
                std::string(new_lines[1].substr(0, new_lines[1].size() - 1))}));
    EXPECT_EQ(new_text.find("\\u"), std::string::npos);
}

}  // namespace
}  // namespace scada::confctl
