// Fuzz target: the name-pattern matcher against its copy from before #446
// (D-326). The input is a pattern, a NUL byte and a name (no NUL: the whole
// input is the pattern and the name is empty): the same answer and the
// same step count from both. Delete it with
// ../reference/src/name_pattern_reference.cpp.

#include "scada/conf/name_pattern.h"
#include "scada/conf/name_pattern_reference.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace {

void check(bool condition) {
    if (!condition) {
        std::abort();
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    const std::string text(bytes.begin(), bytes.end());
    const std::size_t split = text.find('\0');
    const std::string_view whole(text);
    const std::string_view pattern = whole.substr(0, split);
    const std::string_view name = split == std::string_view::npos
                                      ? std::string_view()
                                      : whole.substr(split + 1);
    // From a count that is not 0, as the budgets call it.
    constexpr std::uint64_t BEFORE = 7;
    std::uint64_t ours = BEFORE;
    std::uint64_t theirs = BEFORE;
    const bool matched = scada::conf::matches_name_pattern(pattern, name, ours);
    const bool expected =
        scada::conf::reference::matches_name_pattern(pattern, name, theirs);
    check(matched == expected);
    check(ours == theirs);
    check(scada::conf::matches_name_pattern(pattern, name) == expected);
    return 0;
}
