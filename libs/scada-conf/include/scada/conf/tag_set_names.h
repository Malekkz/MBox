#ifndef SCADA_CONF_TAG_SET_NAMES_H
#define SCADA_CONF_TAG_SET_NAMES_H

// `tag-set-names.json` (configuration schemas 12.3, 13.2): the map from every
// generated owner and queue name of a version's tag set to what it stands
// for, with the version's `config_hash`. Decision D-205 sets its form and
// bound.

#include "scada/common/result.h"
#include "scada/conf/tag_set.h"

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace scada::conf {

// The most entries: every owner and every queue of a tag set (tag database
// contract 14: 1,023 owners, 4,096 queues).
constexpr std::size_t MAX_TAG_SET_NAMES = std::size_t{1023} + 4096;

// The largest file: each entry is at most 160 bytes as written (a name and
// `of` of 31 bytes, a protocol of 10, the longest kind, the punctuation and
// a line break), plus 256 bytes for the rest; rounded up to 1 MiB.
constexpr std::size_t MAX_TAG_SET_NAMES_BYTES = std::size_t{1} << 20U;

// The map of a version, as written and read.
struct TagSetNames {
    // `config_hash` of the version in lower-case hex (64 digits).
    std::string config_hash;
    std::map<std::string, GeneratedName, std::less<>> names;
};

// The text of the file:
//
//   {"format":"scada-tag-set-names","format_version":"1",
//    "config_hash":"<64 hex digits>",
//    "names":{"<name>":{"kind":"process|channel|task|scan","of":"<of>",
//                       "protocol":"<protocol or empty>"}, ...}}
//
// with a line per name, in byte order. INVALID_ARGUMENT for anything
// `parse_tag_set_names` would refuse, so that no file is written that its
// reader refuses.
[[nodiscard]] Result<std::string> write_tag_set_names(
    const TagSetNames& names);

// Reads the file, as outside input: at most MAX_TAG_SET_NAMES_BYTES, the
// members in the order above and nothing else, at most MAX_TAG_SET_NAMES
// names, each a name of the tag database contract of at most 31 bytes; the
// kind one of the four; `of` a process name for `process`, `io` for `scan`,
// an identifier of 2.1 otherwise; the protocol empty or a protocol name.
// DATA_CORRUPT or OUT_OF_RANGE with `detail` saying what is wrong.
[[nodiscard]] Result<TagSetNames> parse_tag_set_names(std::string_view text,
                                                      std::string& detail);

}  // namespace scada::conf

#endif  // SCADA_CONF_TAG_SET_NAMES_H
