#include "scada/confctl/line_diff.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

namespace {

constexpr unsigned char TAB = 0x09;
constexpr unsigned char LINE_FEED = 0x0A;
constexpr unsigned char CARRIAGE_RETURN = 0x0D;
constexpr unsigned char SPACE = 0x20;
constexpr unsigned char DELETE = 0x7F;
constexpr std::uint32_t LAST_C1 = 0x9F;
constexpr std::uint32_t FIRST_C1 = 0x80;
constexpr std::uint32_t FIRST_SURROGATE = 0xD800;
constexpr std::uint32_t LAST_SURROGATE = 0xDFFF;
constexpr std::uint32_t LAST_CODE_POINT = 0x10FFFF;
constexpr std::uint32_t TWO_BYTE_MIN = 0x80;
constexpr std::uint32_t THREE_BYTE_MIN = 0x800;
constexpr std::uint32_t FOUR_BYTE_MIN = 0x10000;
constexpr unsigned char CONTINUATION_MASK = 0xC0;
constexpr unsigned char CONTINUATION = 0x80;
constexpr unsigned char LOW_SIX = 0x3F;
constexpr unsigned SIX = 6;

// The code point that starts at `bytes[at]` and its length, or nothing for
// a byte that does not start a valid UTF-8 sequence.
struct Decoded {
    std::uint32_t code_point = 0;
    std::size_t length = 0;
};

std::optional<Decoded> decode(std::string_view bytes, std::size_t at) noexcept {
    const auto lead = static_cast<unsigned char>(bytes[at]);
    std::size_t length = 0;
    std::uint32_t value = 0;
    std::uint32_t minimum = 0;
    constexpr unsigned char ONE_MASK = 0x80;
    constexpr unsigned char TWO_MASK = 0xE0;
    constexpr unsigned char TWO_LEAD = 0xC0;
    constexpr unsigned char THREE_MASK = 0xF0;
    constexpr unsigned char THREE_LEAD = 0xE0;
    constexpr unsigned char FOUR_MASK = 0xF8;
    constexpr unsigned char FOUR_LEAD = 0xF0;
    constexpr unsigned char TWO_BITS = 0x1F;
    constexpr unsigned char THREE_BITS = 0x0F;
    constexpr unsigned char FOUR_BITS = 0x07;
    if ((lead & ONE_MASK) == 0) {
        return Decoded{lead, 1};
    }
    if ((lead & TWO_MASK) == TWO_LEAD) {
        length = 2;
        value = lead & TWO_BITS;
        minimum = TWO_BYTE_MIN;
    } else if ((lead & THREE_MASK) == THREE_LEAD) {
        length = 3;
        value = lead & THREE_BITS;
        minimum = THREE_BYTE_MIN;
    } else if ((lead & FOUR_MASK) == FOUR_LEAD) {
        length = 4;
        value = lead & FOUR_BITS;
        minimum = FOUR_BYTE_MIN;
    } else {
        return std::nullopt;
    }
    if (bytes.size() - at < length) {
        return std::nullopt;
    }
    for (std::size_t i = 1; i < length; ++i) {
        const auto next = static_cast<unsigned char>(bytes[at + i]);
        if ((next & CONTINUATION_MASK) != CONTINUATION) {
            return std::nullopt;
        }
        value = (value << SIX) | (next & LOW_SIX);
    }
    if (value < minimum || value > LAST_CODE_POINT ||
        (value >= FIRST_SURROGATE && value <= LAST_SURROGATE)) {
        return std::nullopt;
    }
    return Decoded{value, length};
}

bool allowed(std::uint32_t code_point) noexcept {
    if (code_point < SPACE) {
        return code_point == TAB || code_point == LINE_FEED ||
               code_point == CARRIAGE_RETURN;
    }
    return code_point != DELETE &&
           (code_point < FIRST_C1 || code_point > LAST_C1);
}

std::string without_crlf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

// Myers' algorithm over two spans of lines, in linear space: the middle
// snake of each part splits it in two smaller parts (Myers 1986, 4b).
class Differ {
public:
    Differ(std::span<const std::string_view> old_lines,
           std::span<const std::string_view> new_lines, std::size_t max_changes)
        : old_(old_lines),
          new_(new_lines),
          // A middle snake is found by step ceil(D / 2): no step beyond
          // this is needed for a script of at most `max_changes`.
          max_step_((max_changes + 1) / 2),
          offset_(max_step_ + 1),
          forward_(2 * offset_ + 1, 0),
          backward_(2 * offset_ + 1, 0),
          max_changes_(max_changes) {}

    // The script, or nothing over the bound.
    std::optional<std::vector<Edit>> run() {
        if (!build(0, old_.size(), 0, new_.size())) {
            return std::nullopt;
        }
        if (change_count(script_) > max_changes_) {
            return std::nullopt;
        }
        return std::move(script_);
    }

private:
    struct Snake {
        std::size_t changes = 0;
        std::size_t x = 0;  // start, old side
        std::size_t y = 0;  // start, new side
        std::size_t u = 0;  // end, old side
        std::size_t v = 0;  // end, new side
    };

    [[nodiscard]] bool same(std::size_t old_index,
                            std::size_t new_index) const noexcept {
        return old_[old_index] == new_[new_index];
    }

    std::ptrdiff_t& forward(std::ptrdiff_t diagonal) {
        return forward_.at(static_cast<std::size_t>(
            diagonal + static_cast<std::ptrdiff_t>(offset_)));
    }
    std::ptrdiff_t& backward(std::ptrdiff_t diagonal) {
        return backward_.at(static_cast<std::size_t>(
            diagonal + static_cast<std::ptrdiff_t>(offset_)));
    }

    void keep(std::size_t old_index, std::size_t new_index) {
        script_.push_back(Edit{EditKind::KEEP, old_index, new_index});
    }

    // The middle snake of old_[a_lo, a_hi) against new_[b_lo, b_hi), both
    // not empty, in absolute indexes; nothing if it lies past `max_step_`.
    // NOLINTNEXTLINE(readability-function-cognitive-complexity): one algorithm, as the paper writes it
    std::optional<Snake> middle_snake(std::size_t a_lo, std::size_t a_hi,
                                      std::size_t b_lo, std::size_t b_hi) {
        const auto n = static_cast<std::ptrdiff_t>(a_hi - a_lo);
        const auto m = static_cast<std::ptrdiff_t>(b_hi - b_lo);
        const std::ptrdiff_t delta = n - m;
        const bool odd = (delta % 2) != 0;
        std::fill(forward_.begin(), forward_.end(), 0);
        std::fill(backward_.begin(), backward_.end(), 0);
        const auto last = static_cast<std::ptrdiff_t>(max_step_);
        const auto old_at = [&](std::ptrdiff_t index) {
            return a_lo + static_cast<std::size_t>(index);
        };
        const auto new_at = [&](std::ptrdiff_t index) {
            return b_lo + static_cast<std::size_t>(index);
        };
        for (std::ptrdiff_t d = 0; d <= last; ++d) {
            for (std::ptrdiff_t k = -d; k <= d; k += 2) {
                std::ptrdiff_t x =
                    (k == -d || (k != d && forward(k - 1) < forward(k + 1)))
                        ? forward(k + 1)
                        : forward(k - 1) + 1;
                std::ptrdiff_t y = x - k;
                const std::ptrdiff_t start_x = x;
                const std::ptrdiff_t start_y = y;
                while (x < n && y < m && same(old_at(x), new_at(y))) {
                    ++x;
                    ++y;
                }
                forward(k) = x;
                const std::ptrdiff_t c = delta - k;
                if (odd && c >= -(d - 1) && c <= d - 1 &&
                    x + backward(c) >= n) {
                    return Snake{static_cast<std::size_t>((2 * d) - 1),
                                 old_at(start_x), new_at(start_y), old_at(x),
                                 new_at(y)};
                }
            }
            for (std::ptrdiff_t k = -d; k <= d; k += 2) {
                std::ptrdiff_t x =
                    (k == -d || (k != d && backward(k - 1) < backward(k + 1)))
                        ? backward(k + 1)
                        : backward(k - 1) + 1;
                std::ptrdiff_t y = x - k;
                const std::ptrdiff_t start_x = x;
                const std::ptrdiff_t start_y = y;
                while (x < n && y < m &&
                       same(old_at(n - 1 - x), new_at(m - 1 - y))) {
                    ++x;
                    ++y;
                }
                backward(k) = x;
                const std::ptrdiff_t c = delta - k;
                if (!odd && c >= -d && c <= d && x + forward(c) >= n) {
                    return Snake{static_cast<std::size_t>(2 * d), old_at(n - x),
                                 new_at(m - y), old_at(n - start_x),
                                 new_at(m - start_y)};
                }
            }
        }
        return std::nullopt;
    }

    // Appends the script of old_[a_lo, a_hi) against new_[b_lo, b_hi);
    // false if it needs more steps than the bound allows.
    // NOLINTNEXTLINE(misc-no-recursion): each call halves the changes left, so the depth is about log2(max_changes)
    bool build(std::size_t a_lo, std::size_t a_hi, std::size_t b_lo,
               std::size_t b_hi) {
        while (a_lo < a_hi && b_lo < b_hi && same(a_lo, b_lo)) {
            keep(a_lo++, b_lo++);
        }
        std::size_t suffix = 0;
        while (a_hi > a_lo && b_hi > b_lo && same(a_hi - 1, b_hi - 1)) {
            --a_hi;
            --b_hi;
            ++suffix;
        }
        if (a_lo == a_hi) {
            for (std::size_t j = b_lo; j < b_hi; ++j) {
                script_.push_back(Edit{EditKind::ADD, a_lo, j});
            }
        } else if (b_lo == b_hi) {
            for (std::size_t i = a_lo; i < a_hi; ++i) {
                script_.push_back(Edit{EditKind::REMOVE, i, b_lo});
            }
        } else {
            const std::optional<Snake> snake =
                middle_snake(a_lo, a_hi, b_lo, b_hi);
            if (!snake || snake->changes > max_changes_) {
                return false;
            }
            if (!build(a_lo, snake->x, b_lo, snake->y)) {
                return false;
            }
            for (std::size_t i = snake->x, j = snake->y; i < snake->u;
                 ++i, ++j) {
                keep(i, j);
            }
            if (!build(snake->u, a_hi, snake->v, b_hi)) {
                return false;
            }
        }
        for (std::size_t s = 0; s < suffix; ++s) {
            keep(a_hi + s, b_hi + s);
        }
        return change_count(script_) <= max_changes_;
    }

    std::span<const std::string_view> old_;
    std::span<const std::string_view> new_;
    std::size_t max_step_;
    std::size_t offset_;
    std::vector<std::ptrdiff_t> forward_;
    std::vector<std::ptrdiff_t> backward_;
    std::size_t max_changes_;
    std::vector<Edit> script_;
};

// The line as a unified diff shows it: no line feed, `^M` for each CR.
std::string shown(std::string_view line, bool raw) {
    if (line.ends_with('\n')) {
        line.remove_suffix(1);
    }
    if (raw) {
        return std::string(line);
    }
    std::string out;
    out.reserve(line.size());
    for (const char chr : line) {
        if (chr == '\r') {
            out += "^M";
        } else {
            out.push_back(chr);
        }
    }
    return out;
}

std::vector<std::string> lines_of(const Hunk& hunk,
                                  std::span<const std::string_view> old_lines,
                                  std::span<const std::string_view> new_lines,
                                  bool raw) {
    constexpr std::string_view NO_NEWLINE = "\\ No newline at end of file";
    std::vector<std::string> out;
    out.reserve(hunk.edits.size());
    for (const Edit& edit : hunk.edits) {
        const std::string_view line = edit.kind == EditKind::ADD
                                          ? new_lines[edit.new_index]
                                          : old_lines[edit.old_index];
        char mark = ' ';
        if (edit.kind == EditKind::REMOVE) {
            mark = '-';
        } else if (edit.kind == EditKind::ADD) {
            mark = '+';
        }
        out.push_back(std::string(1, mark) + shown(line, raw));
        if (!line.ends_with('\n')) {
            out.emplace_back(NO_NEWLINE);
        }
    }
    return out;
}

}  // namespace

bool is_text(std::string_view bytes) noexcept {
    std::size_t at = 0;
    while (at < bytes.size()) {
        const std::optional<Decoded> decoded = decode(bytes, at);
        if (!decoded || !allowed(decoded->code_point)) {
            return false;
        }
        at += decoded->length;
    }
    return true;
}

bool line_ends_only(std::string_view old_text, std::string_view new_text) {
    return old_text != new_text &&
           without_crlf(old_text) == without_crlf(new_text);
}

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, end - start + 1));
        start = end + 1;
    }
    return lines;
}

std::optional<std::vector<Edit>> diff_lines(
    std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines, std::size_t max_changes) {
    Differ differ(old_lines, new_lines, max_changes);
    return differ.run();
}

std::size_t change_count(std::span<const Edit> script) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(
        script, [](const Edit& edit) { return edit.kind != EditKind::KEEP; }));
}

std::vector<Hunk> make_hunks(std::span<const Edit> script,
                             std::size_t context) {
    std::vector<Hunk> hunks;
    const std::size_t total = script.size();
    const auto is_change = [&script](std::size_t at) {
        return script[at].kind != EditKind::KEEP;
    };
    std::size_t position = 0;
    while (position < total) {
        std::size_t first = position;
        while (first < total && !is_change(first)) {
            ++first;
        }
        if (first == total) {
            break;
        }
        const std::size_t begin =
            first >= position + context ? first - context : position;
        std::size_t last = first;
        std::size_t at = first + 1;
        while (at < total) {
            if (is_change(at)) {
                last = at++;
                continue;
            }
            std::size_t run_end = at;
            while (run_end < total && !is_change(run_end)) {
                ++run_end;
            }
            if (run_end == total || run_end - at > 2 * context) {
                break;
            }
            at = run_end;
        }
        const std::size_t end = std::min(total, last + 1 + context);
        Hunk hunk;
        hunk.edits.assign(script.begin() + static_cast<std::ptrdiff_t>(begin),
                          script.begin() + static_cast<std::ptrdiff_t>(end));
        std::optional<std::size_t> first_old;
        std::optional<std::size_t> first_new;
        for (const Edit& edit : hunk.edits) {
            if (edit.kind != EditKind::ADD) {
                ++hunk.old_count;
                first_old = first_old.value_or(edit.old_index);
            }
            if (edit.kind != EditKind::REMOVE) {
                ++hunk.new_count;
                first_new = first_new.value_or(edit.new_index);
            }
        }
        // A side with no line in the hunk starts at the line before it:
        // the cursor of the first step, which is the count of lines before.
        hunk.old_start =
            first_old ? *first_old + 1 : hunk.edits.front().old_index;
        hunk.new_start =
            first_new ? *first_new + 1 : hunk.edits.front().new_index;
        hunks.push_back(std::move(hunk));
        position = end;
    }
    return hunks;
}

std::vector<std::string> hunk_lines(
    const Hunk& hunk, std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines) {
    return lines_of(hunk, old_lines, new_lines, /*raw=*/false);
}

std::vector<std::string> hunk_lines_raw(
    const Hunk& hunk, std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines) {
    return lines_of(hunk, old_lines, new_lines, /*raw=*/true);
}

}  // namespace scada::confctl
