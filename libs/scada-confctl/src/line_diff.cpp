#include "scada/confctl/line_diff.h"

#include "scada/conf/diagnostic.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {

namespace {

constexpr unsigned char TAB = 0x09;
constexpr unsigned char LINE_FEED = 0x0A;
constexpr unsigned char CARRIAGE_RETURN = 0x0D;
constexpr unsigned char SPACE = 0x20;
constexpr unsigned char DELETE = 0x7F;
// Below it, `is_text` decides which characters may be shown.
constexpr std::uint32_t FIRST_NON_ASCII = 0x80;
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

}  // namespace

std::optional<Decoded> decode_utf8(std::string_view bytes,
                                   std::size_t start) noexcept {
    const auto lead = static_cast<unsigned char>(bytes[start]);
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
    if (bytes.size() - start < length) {
        return std::nullopt;
    }
    for (std::size_t i = 1; i < length; ++i) {
        const auto next = static_cast<unsigned char>(bytes[start + i]);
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

namespace {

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
           std::span<const std::string_view> new_lines, std::size_t max_changes,
           WorkBudget* budget)
        : old_(old_lines),
          new_(new_lines),
          // A middle snake is found by step ceil(D / 2): no step beyond
          // this is needed for a script of at most `max_changes`.
          max_step_((max_changes + 1) / 2),
          offset_(max_step_ + 1),
          forward_(2 * offset_ + 1, 0),
          backward_(2 * offset_ + 1, 0),
          max_changes_(max_changes),
          budget_(budget) {}

    // The script, or nothing over the bound.
    std::optional<std::vector<Edit>> run() {
        if (!build(0, old_.size(), 0, new_.size())) {
            return std::nullopt;
        }
        if (script_.size() > max_changes_) {
            return std::nullopt;
        }
        return std::move(script_);
    }

private:
    struct Snake {
        std::size_t changes = 0;
        std::size_t old_begin = 0;
        std::size_t new_begin = 0;
        std::size_t old_end = 0;
        std::size_t new_end = 0;
    };

    // Takes one unit of the budget; false once it is spent.
    bool charge() noexcept {
        if (budget_ == nullptr) {
            return true;
        }
        if (budget_->remaining == 0) {
            budget_->spent = true;
            return false;
        }
        --budget_->remaining;
        return true;
    }
    [[nodiscard]] bool out_of_work() const noexcept {
        return budget_ != nullptr && budget_->spent;
    }

    // Each comparison costs a unit; none is made once the budget is spent.
    [[nodiscard]] bool same(std::size_t old_index,
                            std::size_t new_index) noexcept {
        return charge() && old_[old_index] == new_[new_index];
    }

    std::ptrdiff_t& forward(std::ptrdiff_t diagonal) {
        return forward_.at(static_cast<std::size_t>(
            diagonal + static_cast<std::ptrdiff_t>(offset_)));
    }
    std::ptrdiff_t& backward(std::ptrdiff_t diagonal) {
        return backward_.at(static_cast<std::size_t>(
            diagonal + static_cast<std::ptrdiff_t>(offset_)));
    }

    // The middle snake of old_[a_lo, a_hi) against new_[b_lo, b_hi), both
    // not empty, in absolute indexes; nothing if it lies past `max_step_`.
    // NOLINTNEXTLINE(readability-function-cognitive-complexity): one algorithm, as the paper writes it
    std::optional<Snake> middle_snake(std::size_t a_lo, std::size_t a_hi,
                                      std::size_t b_lo, std::size_t b_hi) {
        const auto old_size = static_cast<std::ptrdiff_t>(a_hi - a_lo);
        const auto new_size = static_cast<std::ptrdiff_t>(b_hi - b_lo);
        const std::ptrdiff_t delta = old_size - new_size;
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
        for (std::ptrdiff_t step = 0; step <= last; ++step) {
            for (std::ptrdiff_t k = -step; k <= step; k += 2) {
                if (!charge()) {
                    return std::nullopt;
                }
                std::ptrdiff_t old_pos =
                    (k == -step ||
                     (k != step && forward(k - 1) < forward(k + 1)))
                        ? forward(k + 1)
                        : forward(k - 1) + 1;
                std::ptrdiff_t new_pos = old_pos - k;
                const std::ptrdiff_t old_start = old_pos;
                const std::ptrdiff_t new_start = new_pos;
                while (old_pos < old_size && new_pos < new_size &&
                       same(old_at(old_pos), new_at(new_pos))) {
                    ++old_pos;
                    ++new_pos;
                }
                if (out_of_work()) {
                    return std::nullopt;
                }
                forward(k) = old_pos;
                const std::ptrdiff_t mirror = delta - k;
                if (odd && mirror >= -(step - 1) && mirror <= step - 1 &&
                    old_pos + backward(mirror) >= old_size) {
                    return Snake{static_cast<std::size_t>((2 * step) - 1),
                                 old_at(old_start), new_at(new_start),
                                 old_at(old_pos), new_at(new_pos)};
                }
            }
            for (std::ptrdiff_t k = -step; k <= step; k += 2) {
                if (!charge()) {
                    return std::nullopt;
                }
                std::ptrdiff_t old_pos =
                    (k == -step ||
                     (k != step && backward(k - 1) < backward(k + 1)))
                        ? backward(k + 1)
                        : backward(k - 1) + 1;
                std::ptrdiff_t new_pos = old_pos - k;
                const std::ptrdiff_t old_start = old_pos;
                const std::ptrdiff_t new_start = new_pos;
                while (old_pos < old_size && new_pos < new_size &&
                       same(old_at(old_size - 1 - old_pos),
                            new_at(new_size - 1 - new_pos))) {
                    ++old_pos;
                    ++new_pos;
                }
                if (out_of_work()) {
                    return std::nullopt;
                }
                backward(k) = old_pos;
                const std::ptrdiff_t mirror = delta - k;
                if (!odd && mirror >= -step && mirror <= step &&
                    old_pos + forward(mirror) >= old_size) {
                    return Snake{static_cast<std::size_t>(2 * step),
                                 old_at(old_size - old_pos),
                                 new_at(new_size - new_pos),
                                 old_at(old_size - old_start),
                                 new_at(new_size - new_start)};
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
        // Kept lines are not stored: `make_hunks` finds them between the
        // changes, so the script costs its changes, not its lines.
        while (a_lo < a_hi && b_lo < b_hi && same(a_lo, b_lo)) {
            ++a_lo;
            ++b_lo;
        }
        while (a_hi > a_lo && b_hi > b_lo && same(a_hi - 1, b_hi - 1)) {
            --a_hi;
            --b_hi;
        }
        if (out_of_work()) {
            return false;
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
            if (!snake.has_value()) {
                return false;
            }
            const Snake found = snake.value_or(Snake{});
            if (found.changes > max_changes_ ||
                !build(a_lo, found.old_begin, b_lo, found.new_begin) ||
                !build(found.old_end, a_hi, found.new_end, b_hi)) {
                return false;
            }
        }
        return script_.size() <= max_changes_;
    }

    std::span<const std::string_view> old_;
    std::span<const std::string_view> new_;
    std::size_t max_step_;
    std::size_t offset_;
    std::vector<std::ptrdiff_t> forward_;
    std::vector<std::ptrdiff_t> backward_;
    std::size_t max_changes_;
    WorkBudget* budget_;
    std::vector<Edit> script_;
};

// The line as a unified diff shows it: no line feed, `^M` for each CR,
// and each character D-110 escapes written as diagnostics write it.
std::string shown(std::string_view line, bool raw) {
    if (line.ends_with('\n')) {
        line.remove_suffix(1);
    }
    if (raw) {
        return std::string(line);
    }
    std::string out;
    out.reserve(line.size());
    std::size_t position = 0;
    while (position < line.size()) {
        const std::optional<Decoded> decoded = decode_utf8(line, position);
        const std::size_t length = decoded ? decoded->length : 1;
        const std::uint32_t code_point = decoded ? decoded->code_point : 0;
        if (line[position] == '\r') {
            out += "^M";
        } else if (decoded && code_point >= FIRST_NON_ASCII &&
                   conf::needs_escape(code_point)) {
            out += conf::code_point_escape(code_point);
        } else {
            out += line.substr(position, length);
        }
        position += length;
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

// The old and new line before which `change` stands, and after which the
// next step stands.
std::size_t old_after(const Edit& change) noexcept {
    return change.old_index + (change.kind == EditKind::REMOVE ? 1 : 0);
}
std::size_t new_after(const Edit& change) noexcept {
    return change.new_index + (change.kind == EditKind::ADD ? 1 : 0);
}

// Appends `count` kept lines from `old_from` and `new_from` to `edits`.
void append_kept(std::vector<Edit>& edits, std::size_t old_from,
                 std::size_t new_from, std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
        edits.push_back(
            Edit{EditKind::KEEP, old_from + index, new_from + index});
    }
}

// The hunk of `edits`: its starts and counts.
Hunk hunk_of(std::vector<Edit> edits) {
    Hunk hunk;
    hunk.edits = std::move(edits);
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
    // A side with no line in the hunk starts at the line before it: the
    // cursor of the first step, which is the count of lines before.
    hunk.old_start = first_old.has_value() ? first_old.value_or(0) + 1
                                           : hunk.edits.front().old_index;
    hunk.new_start = first_new.has_value() ? first_new.value_or(0) + 1
                                           : hunk.edits.front().new_index;
    return hunk;
}

}  // namespace

bool is_text(std::string_view bytes) noexcept {
    std::size_t position = 0;
    while (position < bytes.size()) {
        const std::optional<Decoded> decoded = decode_utf8(bytes, position);
        if (!decoded || !allowed(decoded->code_point)) {
            return false;
        }
        position += decoded->length;
    }
    return true;
}

bool holds_escaped(std::string_view text) noexcept {
    std::size_t position = 0;
    while (position < text.size()) {
        const std::optional<Decoded> decoded = decode_utf8(text, position);
        if (decoded && decoded->code_point >= FIRST_NON_ASCII &&
            conf::needs_escape(decoded->code_point)) {
            return true;
        }
        position += decoded ? decoded->length : 1;
    }
    return false;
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
    Differ differ(old_lines, new_lines, max_changes, nullptr);
    return differ.run();
}

std::optional<std::vector<Edit>> diff_lines(
    std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines, std::size_t max_changes,
    WorkBudget& budget) {
    if (budget.spent) {
        return std::nullopt;
    }
    Differ differ(old_lines, new_lines, max_changes, &budget);
    return differ.run();
}

std::size_t change_count(std::span<const Edit> script) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(
        script, [](const Edit& edit) { return edit.kind != EditKind::KEEP; }));
}

std::vector<Hunk> make_hunks(std::span<const Edit> script, std::size_t context,
                             std::size_t old_size) {
    std::vector<Hunk> hunks;
    std::size_t first = 0;
    while (first < script.size()) {
        // The changes fewer than 2 x `context` + 1 kept lines apart.
        std::size_t last = first;
        while (last + 1 < script.size() &&
               script[last + 1].old_index - old_after(script[last]) <=
                   2 * context) {
            ++last;
        }
        const Edit& opening = script[first];
        const std::size_t lead = std::min(context, opening.old_index);
        std::vector<Edit> edits;
        append_kept(edits, opening.old_index - lead, opening.new_index - lead,
                    lead);
        for (std::size_t index = first; index <= last; ++index) {
            edits.push_back(script[index]);
            if (index < last) {
                append_kept(
                    edits, old_after(script[index]), new_after(script[index]),
                    script[index + 1].old_index - old_after(script[index]));
            }
        }
        const Edit& closing = script[last];
        append_kept(edits, old_after(closing), new_after(closing),
                    std::min(context, old_size - old_after(closing)));
        hunks.push_back(hunk_of(std::move(edits)));
        first = last + 1;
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
