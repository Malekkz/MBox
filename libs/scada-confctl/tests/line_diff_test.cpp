// The line differences of `scadactl config diff` (D-299): the text check,
// the split into lines, Myers' script against a reference LCS, the bound on
// changed lines, and the hunks as a unified diff shows them.

#include "scada/confctl/line_diff.h"

#include <gtest/gtest.h>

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

// The length of a longest common subsequence, by dynamic programming.
std::size_t lcs(std::span<const std::string_view> a,
                std::span<const std::string_view> b) {
    std::vector<std::vector<std::size_t>> table(
        a.size() + 1, std::vector<std::size_t>(b.size() + 1, 0));
    for (std::size_t i = 1; i <= a.size(); ++i) {
        for (std::size_t j = 1; j <= b.size(); ++j) {
            table[i][j] = a[i - 1] == b[j - 1]
                              ? table[i - 1][j - 1] + 1
                              : std::max(table[i - 1][j], table[i][j - 1]);
        }
    }
    return table[a.size()][b.size()];
}

// Checks that `script` walks both sides in order, keeps only equal lines,
// and that applying it to `a` gives `b`.
void expect_valid(std::span<const Edit> script,
                  std::span<const std::string_view> a,
                  std::span<const std::string_view> b) {
    std::size_t i = 0;
    std::size_t j = 0;
    std::vector<std::string_view> made;
    for (const Edit& edit : script) {
        switch (edit.kind) {
            case EditKind::KEEP:
                ASSERT_EQ(edit.old_index, i);
                ASSERT_EQ(edit.new_index, j);
                ASSERT_EQ(a[i], b[j]);
                made.push_back(a[i]);
                ++i;
                ++j;
                break;
            case EditKind::REMOVE:
                ASSERT_EQ(edit.old_index, i);
                ++i;
                break;
            case EditKind::ADD:
                ASSERT_EQ(edit.new_index, j);
                made.push_back(b[j]);
                ++j;
                break;
        }
    }
    ASSERT_EQ(i, a.size());
    ASSERT_EQ(j, b.size());
    ASSERT_EQ(made, std::vector<std::string_view>(b.begin(), b.end()));
}

// Against the reference LCS on random small inputs: every script is valid
// and shortest, and the bound is exact (D changes pass with D, not D - 1).
TEST(DiffLines, ShortestValidScriptAgainstAReferenceLcs) {
    constexpr std::uint64_t SEED = 278;
    constexpr int CASES = 3000;
    constexpr std::size_t MOST_LINES = 14;
    const std::vector<std::string_view> alphabet = {"a\n", "b\n", "c\n", "d"};
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    for (int test = 0; test < CASES; ++test) {
        std::vector<std::string_view> a(random() % (MOST_LINES + 1));
        std::vector<std::string_view> b(random() % (MOST_LINES + 1));
        // Three letters most of the time, all four now and then.
        const std::size_t letters = (random() % 4 == 0) ? 4 : 3;
        for (std::string_view& line : a) {
            line = alphabet[random() % letters];
        }
        for (std::string_view& line : b) {
            line = alphabet[random() % letters];
        }
        const std::size_t shortest = a.size() + b.size() - (2 * lcs(a, b));
        const std::optional<std::vector<Edit>> script =
            diff_lines(a, b, shortest);
        ASSERT_TRUE(script.has_value()) << "case " << test;
        expect_valid(*script, a, b);
        EXPECT_EQ(change_count(*script), shortest) << "case " << test;
        if (shortest > 0) {
            EXPECT_FALSE(diff_lines(a, b, shortest - 1).has_value())
                << "case " << test;
        }
    }
}

// The bound of D-299, 2,000 changed lines: exactly 2,000 pass, 2,001 do
// not, and the work stops there on a much larger difference.
TEST(DiffLines, TheBoundOfChangedLines) {
    constexpr std::size_t BOUND = 2000;
    std::vector<std::string> old_text;
    std::vector<std::string> new_text;
    for (std::size_t i = 0; i < 1000; ++i) {
        old_text.push_back("old " + std::to_string(i) + "\n");
        new_text.push_back("new " + std::to_string(i) + "\n");
    }
    const auto views = [](const std::vector<std::string>& lines) {
        return std::vector<std::string_view>(lines.begin(), lines.end());
    };
    // 1,000 removed and 1,000 added: 2,000.
    EXPECT_TRUE(diff_lines(views(old_text), views(new_text), BOUND));
    new_text.emplace_back("one more\n");
    EXPECT_FALSE(diff_lines(views(old_text), views(new_text), BOUND));
    // 100,000 lines each side, all different: refused at the bound.
    std::vector<std::string> big_old;
    std::vector<std::string> big_new;
    for (std::size_t i = 0; i < 100'000; ++i) {
        big_old.push_back("x" + std::to_string(i) + "\n");
        big_new.push_back("y" + std::to_string(i) + "\n");
    }
    EXPECT_FALSE(diff_lines(views(big_old), views(big_new), BOUND));
}

std::vector<std::string_view> lines(std::string_view text) {
    return split_lines(text);
}

TEST(Hunks, ContextAndTheStartsOfAUnifiedDiff) {
    const std::string old_text = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n";
    const std::string new_text = "1\n2\n3\n4\nfive\n6\n7\n8\n9\n10\n";
    const auto a = lines(old_text);
    const auto b = lines(new_text);
    const auto script = diff_lines(a, b, 10);
    ASSERT_TRUE(script.has_value());
    const std::vector<Hunk> hunks = make_hunks(*script, 3);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunks[0].old_start, 2U);
    EXPECT_EQ(hunks[0].old_count, 7U);
    EXPECT_EQ(hunks[0].new_start, 2U);
    EXPECT_EQ(hunks[0].new_count, 7U);
    EXPECT_EQ(hunk_lines(hunks[0], a, b),
              (std::vector<std::string>{" 2", " 3", " 4", "-5", "+five", " 6",
                                        " 7", " 8"}));
}

TEST(Hunks, ChangesFarApartAreTwoHunks) {
    std::string old_text;
    for (int i = 1; i <= 20; ++i) {
        old_text += std::to_string(i) + "\n";
    }
    std::string new_text = old_text;
    new_text.replace(0, 2, "one\n");                     // line 1
    new_text.replace(new_text.size() - 3, 2, "twenty");  // line 20
    const auto a = lines(old_text);
    const auto b = lines(new_text);
    const auto script = diff_lines(a, b, 10);
    ASSERT_TRUE(script.has_value());
    const std::vector<Hunk> hunks = make_hunks(*script, 3);
    ASSERT_EQ(hunks.size(), 2U);
    EXPECT_EQ(hunks[0].old_start, 1U);
    EXPECT_EQ(hunks[1].old_start, 17U);
}

TEST(Hunks, AnAddedFileStartsAtLineZero) {
    const auto a = lines("");
    const auto b = lines("x\ny\n");
    const auto script = diff_lines(a, b, 10);
    ASSERT_TRUE(script.has_value());
    const std::vector<Hunk> hunks = make_hunks(*script, 3);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunks[0].old_start, 0U);
    EXPECT_EQ(hunks[0].old_count, 0U);
    EXPECT_EQ(hunks[0].new_start, 1U);
    EXPECT_EQ(hunks[0].new_count, 2U);
}

TEST(Hunks, NoNewlineAtTheEndAndCarriageReturnsShown) {
    const auto a = lines("a\r\nb");
    const auto b = lines("a\r\nc\n");
    const auto script = diff_lines(a, b, 10);
    ASSERT_TRUE(script.has_value());
    const std::vector<Hunk> hunks = make_hunks(*script, 3);
    ASSERT_EQ(hunks.size(), 1U);
    EXPECT_EQ(hunk_lines(hunks[0], a, b),
              (std::vector<std::string>{" a^M", "-b",
                                        "\\ No newline at end of file", "+c"}));
    EXPECT_EQ(hunk_lines_raw(hunks[0], a, b),
              (std::vector<std::string>{" a\r", "-b",
                                        "\\ No newline at end of file", "+c"}));
}

}  // namespace
}  // namespace scada::confctl
