// Fuzz target: the line differences of `scadactl config diff` (D-299). The
// input is two texts of any bytes, as a staged file may hold: the first two
// bytes give the length of the first. Checked: the text and line-end checks
// never fail on any bytes; a script within its bound turns the old lines
// into the new, in order, and is no longer than the bound; on small inputs
// it is a shortest one, against a longest common subsequence computed
// here; and the hunks of two texts shown on a terminal hold no carriage
// return, no control character but tab, and no character D-110 escapes.

#include "scada/conf/diagnostic.h"
#include "scada/confctl/line_diff.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::confctl::Edit;
using scada::confctl::EditKind;

void check(bool condition) {
    if (!condition) {
        std::abort();
    }
}

std::size_t lcs(std::span<const std::string_view> old_lines,
                std::span<const std::string_view> new_lines) {
    std::vector<std::size_t> row(new_lines.size() + 1, 0);
    for (const std::string_view line : old_lines) {
        std::size_t diagonal = 0;
        for (std::size_t new_at = 1; new_at <= new_lines.size(); ++new_at) {
            const std::size_t above = row[new_at];
            row[new_at] = line == new_lines[new_at - 1]
                              ? diagonal + 1
                              : std::max(row[new_at], row[new_at - 1]);
            diagonal = above;
        }
    }
    return row[new_lines.size()];
}

// The changes of `script` walk both sides in order, the lines between
// them kept and equal.
void check_script(std::span<const Edit> script,
                  std::span<const std::string_view> old_lines,
                  std::span<const std::string_view> new_lines) {
    std::size_t old_at = 0;
    std::size_t new_at = 0;
    const auto keep_until = [&](std::size_t old_until) {
        check(old_until >= old_at);
        for (; old_at < old_until; ++old_at, ++new_at) {
            check(new_at < new_lines.size() &&
                  old_lines[old_at] == new_lines[new_at]);
        }
    };
    for (const Edit& edit : script) {
        check(edit.kind != EditKind::KEEP && edit.new_index >= new_at &&
              edit.old_index >= old_at &&
              edit.old_index - old_at == edit.new_index - new_at);
        keep_until(edit.old_index);
        if (edit.kind == EditKind::REMOVE) {
            check(old_at < old_lines.size());
            ++old_at;
        } else {
            check(new_at < new_lines.size());
            ++new_at;
        }
    }
    check(old_lines.size() - old_at == new_lines.size() - new_at);
    keep_until(old_lines.size());
}

// A line as the text output shows it: no CR, no LF, no control character
// but tab, and no character that D-110 escapes.
void check_shown(std::string_view line) {
    constexpr unsigned char SPACE = 0x20;
    constexpr std::uint32_t FIRST_NON_ASCII = 0x80;
    std::size_t position = 0;
    while (position < line.size()) {
        const auto value = static_cast<unsigned char>(line[position]);
        check(value >= SPACE || line[position] == '\t');
        const std::optional<scada::confctl::Decoded> decoded =
            scada::confctl::decode_utf8(line, position);
        check(decoded.has_value());
        const scada::confctl::Decoded found =
            decoded.value_or(scada::confctl::Decoded{});
        check(found.code_point < FIRST_NON_ASCII ||
              !scada::conf::needs_escape(found.code_point));
        position += std::max<std::size_t>(found.length, 1);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    constexpr std::size_t HEADER = 2;
    constexpr unsigned BYTE = 8;
    constexpr std::size_t BOUND = 64;
    constexpr std::size_t SMALL = 40;
    if (size < HEADER) {
        return 0;
    }
    const std::span<const std::uint8_t> bytes(data, size);
    const std::size_t rest = size - HEADER;
    const std::size_t first =
        ((static_cast<std::size_t>(bytes[0]) << BYTE) | bytes[1]) % (rest + 1);
    const std::string input(bytes.begin() + HEADER, bytes.end());
    const std::string_view old_text = std::string_view(input).substr(0, first);
    const std::string_view new_text = std::string_view(input).substr(first);

    const bool text =
        scada::confctl::is_text(old_text) && scada::confctl::is_text(new_text);
    static_cast<void>(scada::confctl::line_ends_only(old_text, new_text));
    const std::vector<std::string_view> old_lines =
        scada::confctl::split_lines(old_text);
    const std::vector<std::string_view> new_lines =
        scada::confctl::split_lines(new_text);
    const std::optional<std::vector<Edit>> script =
        scada::confctl::diff_lines(old_lines, new_lines, BOUND);
    if (!script) {
        if (old_lines.size() <= SMALL && new_lines.size() <= SMALL) {
            check(old_lines.size() + new_lines.size() -
                      (2 * lcs(old_lines, new_lines)) >
                  BOUND);
        }
        return 0;
    }
    check_script(*script, old_lines, new_lines);
    const std::size_t changes = scada::confctl::change_count(*script);
    check(changes <= BOUND);
    if (old_lines.size() <= SMALL && new_lines.size() <= SMALL) {
        check(changes == old_lines.size() + new_lines.size() -
                             (2 * lcs(old_lines, new_lines)));
    }
    const std::vector<scada::confctl::Hunk> hunks =
        scada::confctl::make_hunks(*script, 3, old_lines.size());
    std::size_t changed_in_hunks = 0;
    for (const scada::confctl::Hunk& hunk : hunks) {
        changed_in_hunks += scada::confctl::change_count(hunk.edits);
        if (!text) {
            continue;
        }
        for (const std::string& line :
             scada::confctl::hunk_lines(hunk, old_lines, new_lines)) {
            check_shown(line);
        }
    }
    check(changed_in_hunks == changes);
    return 0;
}
