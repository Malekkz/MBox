#ifndef SCADA_CONF_CONFIG_ID_H
#define SCADA_CONF_CONFIG_ID_H

// `config_id`, the identity of a configuration tree that does not depend on
// the unit (configuration schemas contract 12.8; ruling O-6).

#include "scada/common/config_id_stream.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tree.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

// The `config_id` of `tree`: SHA-256 of the text "scada-config-tree", the
// encoding version 1 (u32), then for each file in byte order of its path the
// path (text), its length (u64) and its bytes. Integers are little-endian; a
// text is its length (u32) and its bytes. It covers every byte of every file,
// so another line end gives another id. A path or file longer than its field
// cannot occur: stage 1 bounds both (1.3).
[[nodiscard]] Sha256Digest config_id(const Tree& tree);

// `config_id` fed one file at a time (`scada/common/config_id_stream.h`):
// root computes it from the staged tree as it reads it (13.1).
using scada::ConfigIdStream;

// What root keeps of a staged tree (13.1): the `config_id` of its files and
// their paths, without their bytes.
struct TreeDigest {
    Sha256Digest config_id{};
    // The paths of the files stage 1 kept, in byte order.
    std::vector<std::string> files;
};

// Stage 1 of the tree below the directory open on `dir`, as `scan_tree` of a
// descriptor runs it, with the same problems added to `diagnostics`, and the
// `config_id` of the files it kept, streamed: at most one chunk of a file is
// held at a time. A second pass reads each file again in byte order of its
// path, one component at a time without following links; a file that is no
// longer the one stage 1 read (another inode, another length, a link) fails
// with IO_ERROR "the configuration tree changed while it was read". Other
// failures are those of `scan_tree`. The id equals `config_id(scan_tree(...))`
// of an unchanged tree.
[[nodiscard]] Result<TreeDigest> digest_tree(int dir, Diagnostics& diagnostics,
                                             const ScanLimits& limits = {});

// `bytes` as lower-case hexadecimal digits, two per byte: the form of
// `config_id` and `config_hash` in the files beside a tree (13.2, 13.3).
[[nodiscard]] std::string hex_text(std::span<const std::uint8_t> bytes);

}  // namespace scada::conf

#endif  // SCADA_CONF_CONFIG_ID_H
