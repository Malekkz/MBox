#ifndef SCADA_CONF_CONFIG_ID_H
#define SCADA_CONF_CONFIG_ID_H

// `config_id`, the identity of a configuration tree that does not depend on
// the unit (configuration schemas contract 12.8; ruling O-6).

#include "scada/common/sha256.h"
#include "scada/conf/tree.h"

#include <cstdint>
#include <span>
#include <string>

namespace scada::conf {

// The `config_id` of `tree`: SHA-256 of the text "scada-config-tree", the
// encoding version 1 (u32), then for each file in byte order of its path the
// path (text), its length (u64) and its bytes. Integers are little-endian; a
// text is its length (u32) and its bytes. It covers every byte of every file,
// so another line end gives another id. A path or file longer than its field
// cannot occur: stage 1 bounds both (1.3).
[[nodiscard]] Sha256Digest config_id(const Tree& tree);

// `bytes` as lower-case hexadecimal digits, two per byte: the form of
// `config_id` and `config_hash` in the files beside a tree (13.2, 13.3).
[[nodiscard]] std::string hex_text(std::span<const std::uint8_t> bytes);

}  // namespace scada::conf

#endif  // SCADA_CONF_CONFIG_ID_H
