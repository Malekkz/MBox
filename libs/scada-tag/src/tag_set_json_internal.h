#ifndef SCADA_TAG_SRC_TAG_SET_JSON_INTERNAL_H
#define SCADA_TAG_SRC_TAG_SET_JSON_INTERNAL_H

// `write_tag_set_json` with its size limit given, so that a test reaches the
// limit, which no valid tag set reaches (D-164).

#include "scada/common/result.h"
#include "scada/tag/tag_set.h"

#include <cstdint>
#include <string>

namespace scada::tag {

// As `write_tag_set_json`, with `limit` in place of MAX_TAG_SET_JSON_BYTES.
[[nodiscard]] Result<std::string> write_tag_set_json_limited(
    const TagSet& tag_set, std::uint64_t limit, std::string& detail);

}  // namespace scada::tag

#endif  // SCADA_TAG_SRC_TAG_SET_JSON_INTERNAL_H
