// The time of `scadactl config diff` at its work budget (D-299): staging/
// against the active version, with twelve 1 MiB files of alternating lines
// at the limit of 2,000 changed lines each, the slowest kind of pair
// measured (about 1.2 s each with the release flags on x86-64). Without the
// budget, about 15 s under the store lock; with it, the line diffs stop at
// about 2 s and the rest are listed as "work_limit". A performance test,
// with release flags and its own time limit. Invented examples only.

#include "diff_fixture.h"

#include "scada/confctl/commands.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <string>

namespace scada::confctl {
namespace {

using test_support::DiffCommand;
using test_support::Files;

// The bound: about 2 s of line diffs, and the reading and hashing of 24 MiB
// (about 0.03 s a MiB, D-299), with room for a slower runner.
constexpr double MAX_SECONDS = 6.0;
constexpr std::size_t FILES = 12;
constexpr std::size_t MIB = std::size_t{1024} * 1024;
constexpr std::size_t CHANGES = 2000;

// 1 MiB of lines "a" and "b" in turn; with `changed`, one line in every
// 524 replaced by "c" at even spacing: 1,000 lines, 2,000 changes.
std::string alternating(bool changed) {
    std::string text;
    text.reserve(MIB);
    constexpr std::size_t LINES = MIB / 2;
    for (std::size_t line = 0; line < LINES; ++line) {
        text += line % 2 == 0 ? "a\n" : "b\n";
    }
    if (changed) {
        constexpr std::size_t REPLACED = CHANGES / 2;
        for (std::size_t index = 0; index < REPLACED; ++index) {
            const std::size_t line = ((index * 2) + 1) * LINES / (REPLACED * 2);
            text[line * 2] = 'c';
        }
    }
    return text;
}

Files tree_of(bool changed) {
    Files files = {{"system.yaml", "unit: { id: one }\n"}};
    for (std::size_t file = 0; file < FILES; ++file) {
        files["tags/f" + std::to_string(file) + ".yaml"] = alternating(changed);
    }
    return files;
}

TEST_F(DiffCommand, TheWorkBudgetBoundsTheTimeUnderTheLock) {
    commit(tree_of(false));
    stage(tree_of(true));
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(run(/*json=*/true), EXIT_OK) << err();
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    EXPECT_NE(out().find(R"("hunks_omitted":"work_limit")"), std::string::npos);
    EXPECT_NE(out().find(R"("hunks":[)"), std::string::npos);
    EXPECT_LT(seconds, MAX_SECONDS);
    RecordProperty("seconds", std::to_string(seconds));
}

}  // namespace
}  // namespace scada::confctl
