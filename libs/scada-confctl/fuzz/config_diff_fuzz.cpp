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

std::size_t lcs(std::span<const std::string_view> a,
                std::span<const std::string_view> b) {
    std::vector<std::size_t> row(b.size() + 1, 0);
    for (const std::string_view line : a) {
        std::size_t diagonal = 0;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t above = row[j];
            row[j] =
                line == b[j - 1] ? diagonal + 1 : std::max(row[j], row[j - 1]);
            diagonal = above;
        }
    }
    return row[b.size()];
}

void check_script(std::span<const Edit> script,
                  std::span<const std::string_view> a,
                  std::span<const std::string_view> b) {
    std::size_t i = 0;
    std::size_t j = 0;
    for (const Edit& edit : script) {
        if (edit.kind == EditKind::KEEP) {
            check(edit.old_index == i && edit.new_index == j && i < a.size() &&
                  j < b.size() && a[i] == b[j]);
            ++i;
            ++j;
        } else if (edit.kind == EditKind::REMOVE) {
            check(edit.old_index == i && i < a.size());
            ++i;
        } else {
            check(edit.new_index == j && j < b.size());
            ++j;
        }
    }
    check(i == a.size() && j == b.size());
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
    const std::vector<std::string_view> a =
        scada::confctl::split_lines(old_text);
    const std::vector<std::string_view> b =
        scada::confctl::split_lines(new_text);
    const std::optional<std::vector<Edit>> script =
        scada::confctl::diff_lines(a, b, BOUND);
    if (!script) {
        if (a.size() <= SMALL && b.size() <= SMALL) {
            check(a.size() + b.size() - (2 * lcs(a, b)) > BOUND);
        }
        return 0;
    }
    check_script(*script, a, b);
    const std::size_t changes = scada::confctl::change_count(*script);
    check(changes <= BOUND);
    if (a.size() <= SMALL && b.size() <= SMALL) {
        check(changes == a.size() + b.size() - (2 * lcs(a, b)));
    }
    const std::vector<scada::confctl::Hunk> hunks =
        scada::confctl::make_hunks(*script, 3);
    std::size_t changed_in_hunks = 0;
    for (const scada::confctl::Hunk& hunk : hunks) {
        changed_in_hunks += scada::confctl::change_count(hunk.edits);
        if (!text) {
            continue;
        }
        for (const std::string& line : scada::confctl::hunk_lines(hunk, a, b)) {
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
