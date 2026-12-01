#ifndef SCADA_CONF_NAME_PATTERN_H
#define SCADA_CONF_NAME_PATTERN_H

// Name patterns (configuration schemas contract 2.5): `*` matches any
// characters within one segment, `?` exactly one character of a segment.
// Shared by the points a health rule applies to (stage 4), the patterns
// of aggregates in run-time expressions (stage 5, D-117), and the driver's
// compile step, which resolves `applies_to` the same way (D-185).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::conf {

// True if `name` matches `pattern`, the whole of both; any text is a
// valid pattern, and one without `*` or `?` matches only itself. Linear in
// their lengths times the number of `*` retried, with no allocation.
// Public: validation and a driver's compile step call it alike.
[[nodiscard]] bool matches_name_pattern(std::string_view pattern,
                                        std::string_view name);

// As above, and adds to `steps` the steps the match took: one per character
// of `name` compared, retried after a `*` or passed, for a budget of the
// work (D-117).
[[nodiscard]] bool matches_name_pattern(std::string_view pattern,
                                        std::string_view name,
                                        std::uint64_t& steps);

// True if `text` holds `*` or `?`, so that it is a pattern and not a name.
// Any text; no allocation.
[[nodiscard]] bool is_name_pattern(std::string_view text) noexcept;

// 1.3, 4.9: the most health rules that may apply to one point (CF-617; the
// owner's ruling of 2026-12-01, D-204). Validation and a driver's compile
// step count them the same way.
inline constexpr std::size_t MAX_HEALTH_RULES_PER_POINT = 16;

// The places in `names` of the names `pattern` (2.5) matches, ascending
// (D-204). `names` must be sorted ascending (std::less on string_view);
// unsorted, some matches are missed. Only the names that start with the
// pattern's literal prefix, the text before its first `*` or `?`, can
// match, so only they are compared: a binary search finds their range, and
// a pattern whose prefix no name has costs nothing and gives an empty
// list. Each name compared adds RUN_TIME_NAME_WORK (expand.h) and the
// matcher's steps to `work`. Nothing (no list) when `work` reaches `limit`
// before a name is to be compared; `work` then holds what was spent, which
// may pass `limit` by one name's work. Allocates the list. Shared by
// validation's resolution of `applies_to` and a driver's compile step.
[[nodiscard]] std::optional<std::vector<std::size_t>> match_sorted_names(
    std::string_view pattern, std::span<const std::string_view> names,
    std::uint64_t& work, std::uint64_t limit);

}  // namespace scada::conf

#endif  // SCADA_CONF_NAME_PATTERN_H
