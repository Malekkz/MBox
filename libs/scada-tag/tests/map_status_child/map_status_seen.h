#ifndef SCADA_TAG_TESTS_MAP_STATUS_SEEN_H
#define SCADA_TAG_TESTS_MAP_STATUS_SEEN_H

// What the observer of the MapStatus tests saw (contract 3.3, 2.2; #117),
// written by `scada-tag-test-map-status-child` to its standard output and
// read by the test through a pipe. Both are built from this one header, so
// the layout agrees.

#include "scada/tag/scada_tag.h"

#include <cstdint>
#include <string_view>

namespace scada::tag::testing {

// The limit the observer lowers, as its third argument names it.
inline constexpr std::string_view LIMIT_DESCRIPTORS = "descriptors";
inline constexpr std::string_view LIMIT_LOCKED_MEMORY = "locked-memory";

struct MapStatusSeen {
    int observe = -1;
    int proc_status = -1;
    std::uint8_t proc_down = 1;
    int lowered = -1;  // 0 once the limit was lowered
    int resolve = -1;
    int read = -1;
    std::uint8_t quality = 0;
    std::uint16_t flags = 0;
    int first_status = -1;
    scada_map_status first{};
    int raised = -1;  // 0 once the limit was given back
    int resolve_again = -1;
    int read_again = -1;
    std::uint16_t flags_again = 0;
    scada_map_status second{};
};

}  // namespace scada::tag::testing

#endif  // SCADA_TAG_TESTS_MAP_STATUS_SEEN_H
