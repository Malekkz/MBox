// Fuzz target: the line differences of `scadactl config diff` (D-299). The
// input is two texts of any bytes, as a staged file may hold: the first two
// bytes give the length of the first. Checked: the text and line-end checks
// never fail on any bytes; a script within its bound turns the old lines
// into the new, in order, and is no longer than the bound; on small inputs
// it is a shortest one, against a longest common subsequence computed
// here; and the hunks of two texts shown on a terminal hold no carriage
// return and no control character but tab.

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

void check_script(std::span<const Edit> script,
                  std::span<const std::string_view> old_lines,
                  std::span<const std::string_view> new_lines) {
    std::size_t old_at = 0;
    std::size_t new_at = 0;
    for (const Edit& edit : script) {
        if (edit.kind == EditKind::KEEP) {
            check(edit.old_index == old_at && edit.new_index == new_at &&
                  old_at < old_lines.size() && new_at < new_lines.size() &&
                  old_lines[old_at] == new_lines[new_at]);
            ++old_at;
            ++new_at;
        } else if (edit.kind == EditKind::REMOVE) {
            check(edit.old_index == old_at && old_at < old_lines.size());
            ++old_at;
        } else {
            check(edit.new_index == new_at && new_at < new_lines.size());
            ++new_at;
        }
    }
    check(old_at == old_lines.size() && new_at == new_lines.size());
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
        scada::confctl::make_hunks(*script, 3);
    std::size_t changed_in_hunks = 0;
    for (const scada::confctl::Hunk& hunk : hunks) {
        changed_in_hunks += scada::confctl::change_count(hunk.edits);
        if (!text) {
            continue;
        }
        for (const std::string& line :
             scada::confctl::hunk_lines(hunk, old_lines, new_lines)) {
            for (const char chr : line) {
                const auto value = static_cast<unsigned char>(chr);
                constexpr unsigned char SPACE = 0x20;
                check(chr != '\r' && chr != '\n' &&
                      (value >= SPACE || chr == '\t'));
            }
        }
    }
    check(changed_in_hunks == changes);
    return 0;
}
