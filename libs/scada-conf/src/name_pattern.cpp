#include "scada/conf/name_pattern.h"

#include "scada/conf/expand.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::conf {

bool matches_name_pattern(std::string_view pattern, std::string_view name) {
    std::uint64_t unused = 0;
    return matches_name_pattern(pattern, name, unused);
}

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
            // A run of `*` is taken at once: name[pos] is not `*` (the
            // branch above took it), so each `*` of the run would take one
            // step here, leaving `pos` where it is, and end with `star` on
            // the run's last. The same state and steps, without the walk
            // (#446, D-326).
            const std::size_t end = std::min(
                pattern.find_first_not_of('*', cursor), pattern.size());
            steps += end - cursor - 1;  // the first `*` was counted above
            star = end - 1;
            cursor = end;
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

bool is_name_pattern(std::string_view text) noexcept {
    return text.find_first_of("*?") != std::string_view::npos;
}

std::optional<std::vector<std::size_t>> match_sorted_names(
    std::string_view pattern, std::span<const std::string_view> names,
    std::uint64_t& work, std::uint64_t limit) {
    const std::string_view prefix =
        pattern.substr(0, pattern.find_first_of("*?"));
    std::vector<std::size_t> found;
    for (auto name = std::lower_bound(names.begin(), names.end(), prefix);
         name != names.end() && name->starts_with(prefix); ++name) {
        if (work >= limit) {
            return std::nullopt;
        }
        std::uint64_t steps = 0;
        const bool hit = matches_name_pattern(pattern, *name, steps);
        work += RUN_TIME_NAME_WORK + steps;
        if (hit) {
            found.push_back(static_cast<std::size_t>(name - names.begin()));
        }
    }
    return found;
}

}  // namespace scada::conf
