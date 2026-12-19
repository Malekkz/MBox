#ifndef SCADA_CONFCTL_LINE_DIFF_H
#define SCADA_CONFCTL_LINE_DIFF_H

// The line differences of `scadactl config diff` (decision D-299): Myers'
// O(ND) algorithm in linear space, bounded by the number of changed lines,
// written here so that no outside dependency (and nothing GPL) is needed.
// It reads staged files, which are outside input: every function here takes
// any bytes.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

// A code point decoded from UTF-8 and the bytes it took.
struct Decoded {
    std::uint32_t code_point = 0;
    std::size_t length = 0;
};

// The code point whose UTF-8 form starts at `bytes[start]`, or nothing if
// none does there: an overlong form, a surrogate, a value above U+10FFFF,
// a sequence cut short, or a byte that cannot start one.
[[nodiscard]] std::optional<Decoded> decode_utf8(std::string_view bytes,
                                                 std::size_t start) noexcept;

// True if `bytes` may be shown as text on a terminal: valid UTF-8 (no
// overlong form, no surrogate, nothing above U+10FFFF), and no control
// character but tab, line feed and carriage return: no NUL, no other C0
// control, no DEL and no C1 control (U+0080 to U+009F). A staged file
// passed stage 1 only, so it may hold any bytes in an allowed path.
[[nodiscard]] bool is_text(std::string_view bytes) noexcept;

// True if `text` holds a character other than ASCII that diagnostics
// escape (`conf::needs_escape`, D-110): a line that `hunk_lines` shows
// with an escape.
[[nodiscard]] bool holds_escaped(std::string_view text) noexcept;

// True if `old_text` and `new_text` differ and are equal once every CR LF
// of both is read as LF: a change of line ends alone.
[[nodiscard]] bool line_ends_only(std::string_view old_text,
                                  std::string_view new_text);

// The lines of `text`, each with its line feed if it has one; the last
// one has none when the text does not end with one. Empty text has no
// lines.
[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view text);

enum class EditKind : std::uint8_t {
    KEEP,    // the line is in both
    REMOVE,  // the line of the old text is not in the new
    ADD,     // the line of the new text is not in the old
};

// One step of an edit script: KEEP names a line of each side, REMOVE one of
// the old side, ADD one of the new side (0-based).
struct Edit {
    EditKind kind = EditKind::KEEP;
    std::size_t old_index = 0;
    std::size_t new_index = 0;

    friend bool operator==(const Edit&, const Edit&) = default;
};

// The changes of a shortest edit script turning `old_lines` into
// `new_lines`, in order: its REMOVE and ADD steps only, the lines between
// them kept (a REMOVE carries the new side's cursor, an ADD the old side's).
// Nothing if every script needs more than `max_changes` removed and added
// lines together. The work is bounded by about
// (old + new lines) x min(changes, max_changes), and the memory by
// about 5 x max_changes integers, apart from the lines.
[[nodiscard]] std::optional<std::vector<Edit>> diff_lines(
    std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines, std::size_t max_changes);

// The work several `diff_lines` calls share, so that the time of a whole
// command is bounded and not only that of one pair (D-299): each comparison
// of two lines and each diagonal the search visits costs one unit.
struct WorkBudget {
    std::uint64_t remaining = 0;
    // Set when a call needed more than was left: that call gave nothing,
    // and every later call gives nothing.
    bool spent = false;
};

// As above, charging the work to `budget`: nothing, with `budget.spent`
// set, once the budget runs out, whether before the call or in it.
[[nodiscard]] std::optional<std::vector<Edit>> diff_lines(
    std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines, std::size_t max_changes,
    WorkBudget& budget);

// The removed and added lines of `script`.
[[nodiscard]] std::size_t change_count(std::span<const Edit> script) noexcept;

// A group of changes with up to `context` kept lines around them, as a
// unified diff shows it. The starts are 1-based line numbers; a side with
// no lines in the hunk starts at the line before it (0 at the top), as in
// `@@ -0,0 +1,3 @@`.
struct Hunk {
    std::size_t old_start = 0;
    std::size_t old_count = 0;
    std::size_t new_start = 0;
    std::size_t new_count = 0;
    // The hunk's steps, in order: its changes and the kept lines between
    // and around them.
    std::vector<Edit> edits;
};

// The hunks of `script`, the changes `diff_lines` gives for an old side of
// `old_size` lines: changes less than 2 x `context` + 1 kept lines apart
// share one hunk, and the kept lines around them are put back.
[[nodiscard]] std::vector<Hunk> make_hunks(std::span<const Edit> script,
                                           std::size_t context,
                                           std::size_t old_size);

// The lines of one hunk as a unified diff writes them: ' ', '-' or '+',
// then the line without its line feed, each carriage return shown as `^M`
// so that none reaches the terminal, and each invisible or reordering
// character escaped as diagnostics escape it (`conf::needs_escape`,
// D-110), `\u202E` for example; a line without a line feed at the end
// of its file is followed by `\ No newline at end of file`.
[[nodiscard]] std::vector<std::string> hunk_lines(
    const Hunk& hunk, std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines);

// The same lines for JSON: the line as it is, without its line feed (a
// carriage return and the characters D-110 escapes kept, for the JSON
// writer to escape).
[[nodiscard]] std::vector<std::string> hunk_lines_raw(
    const Hunk& hunk, std::span<const std::string_view> old_lines,
    std::span<const std::string_view> new_lines);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_LINE_DIFF_H
