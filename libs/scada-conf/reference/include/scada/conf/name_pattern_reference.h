// TEST ONLY: the name-pattern matcher as it was before #446, kept so that a
// test and a fuzz target can show the library's matcher gives the same
// answer and the same step count for every input (D-326). Delete it, and
// its users, in the pull request that next changes the pattern rules of
// configuration schemas 2.5 or how D-117 counts a match's steps.

#ifndef SCADA_CONF_NAME_PATTERN_REFERENCE_H
#define SCADA_CONF_NAME_PATTERN_REFERENCE_H

#include <cstdint>
#include <string_view>

namespace scada::conf::reference {

// The pre-#446 matches_name_pattern with steps: the same contract as
// scada::conf::matches_name_pattern(pattern, name, steps).
[[nodiscard]] bool matches_name_pattern(std::string_view pattern,
                                        std::string_view name,
                                        std::uint64_t& steps);

}  // namespace scada::conf::reference

#endif  // SCADA_CONF_NAME_PATTERN_REFERENCE_H
