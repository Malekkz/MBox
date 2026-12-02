#include "scada/conf/config_id.h"

#include "scada/common/sha256.h"
#include "scada/conf/tree.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

namespace {

constexpr unsigned NIBBLE_BITS = 4;
constexpr std::uint8_t NIBBLE_MASK = 0x0FU;

}  // namespace

Sha256Digest config_id(const Tree& tree) {
    // The tree is sorted by path as scanned; sort again so that the id never
    // depends on how a caller built it.
    std::vector<const TreeFile*> files;
    files.reserve(tree.files.size());
    for (const TreeFile& file : tree.files) {
        files.push_back(&file);
    }
    std::ranges::sort(files, [](const TreeFile* lhs, const TreeFile* rhs) {
        return lhs->path < rhs->path;
    });
    ConfigIdStream stream;
    for (const TreeFile* file : files) {
        stream.begin_file(file->path, file->content.size());
        stream.update(file->content);
    }
    return stream.finish();
}

std::string hex_text(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    std::string out;
    out.reserve(2 * bytes.size());
    for (const std::uint8_t byte : bytes) {
        out.push_back(DIGITS[byte >> NIBBLE_BITS]);
        out.push_back(DIGITS[byte & NIBBLE_MASK]);
    }
    return out;
}

}  // namespace scada::conf
