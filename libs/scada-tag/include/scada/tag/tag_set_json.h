#ifndef SCADA_TAG_TAG_SET_JSON_H
#define SCADA_TAG_TAG_SET_JSON_H

// The tag-set file: one JSON document that lists processes, owners, queues
// and tags. It is the format of `tag-set.json` (configuration schemas
// contract 13.2; decision D-162), which `scada-conf` writes for each
// committed version and `scada-tagd` reads. Nothing but this header knows
// the format. `README.md` of this library describes it.

#include "scada/common/result.h"
#include "scada/tag/tag_set.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace scada::tag {

// The version this parser reads (`"format"` in the file).
inline constexpr std::uint32_t TAG_SET_JSON_FORMAT = 1;

// The largest document the parser accepts, in bytes: 320 MiB. The largest
// document of a valid tag set is 274,928,748 bytes (every count limit of
// the contract, every name at its longest, every number and flag at its
// longest text; decision D-164), so the writer never refuses a tag set that
// `validate` accepts.
inline constexpr std::size_t MAX_TAG_SET_JSON_BYTES =
    std::size_t{320} * 1024 * 1024;

// Parses a tag-set file. `text` is outside input: the whole document is
// parsed and checked before anything is returned, and nothing in it drives
// an allocation or a loop before it is checked against the limits of the
// contract.
//
// The result holds the entries in file order, with defaults filled in. It
// has the right shape but is not yet checked against the contract; `validate`,
// `config_hash` and `build_header` do that.
//
// On an error `detail` is replaced by "line <l>, column <c>: <what>";
// otherwise it is left unchanged.
[[nodiscard]] Result<TagSet> parse_tag_set_json(std::string_view text,
                                                std::string& detail);

// Writes `tag_set` in this format, as the parser reads it: every field
// written, defaults included, and each list sorted by name as bytes, so that
// the text depends on the tag set only, not on the order of its entries.
// The tag set is checked with `validate` first. Fails with OUT_OF_RANGE when
// the document would be larger than MAX_TAG_SET_JSON_BYTES, so that the
// parser can always read what it writes. A document it writes parses back to
// a tag set with the same `config_hash`. On an error `detail` is replaced as
// by `validate`, or by the size; otherwise it is left unchanged.
[[nodiscard]] Result<std::string> write_tag_set_json(const TagSet& tag_set,
                                                     std::string& detail);

// The bytes `write_tag_set_json` would write for `tag_set`, without writing
// them, for a check of the limit. For a tag set that is not valid the count
// is that of the text the writer would make were it allowed.
[[nodiscard]] std::uint64_t tag_set_json_size(const TagSet& tag_set);

}  // namespace scada::tag

#endif  // SCADA_TAG_TAG_SET_JSON_H
