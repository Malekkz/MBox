// TEST ONLY: matches_name_pattern of libscada-conf as it was before #446
// (main at d701f80b), copied verbatim but for this comment and the
// namespace. The differential test and fuzz target compare the library's
// matcher with it (D-326).

#include "scada/conf/name_pattern_reference.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace scada::conf::reference {

bool matches_name_pattern(std::string_view pattern, std::string_view name,
                          std::uint64_t& steps) {
    std::size_t cursor = 0;
    std::size_t pos = 0;
    std::size_t star = std::string_view::npos;
    std::size_t resume = 0;
    while (pos < name.size()) {
        ++steps;
        if (cursor < pattern.size() &&
            (pattern[cursor] == name[pos] ||
             (pattern[cursor] == '?' && name[pos] != '.'))) {
            ++cursor;
            ++pos;
        } else if (cursor < pattern.size() && pattern[cursor] == '*') {
            star = cursor++;
            resume = pos;
        } else if (star != std::string_view::npos && name[resume] != '.') {
            cursor = star + 1;
            pos = ++resume;
        } else {
            return false;
        }
    }
    while (cursor < pattern.size() && pattern[cursor] == '*') {
        ++cursor;
    }
    return cursor == pattern.size();
}

}  // namespace scada::conf::reference
