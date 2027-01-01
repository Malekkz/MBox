#include "scada/conf/check_output.h"

#include "scada/conf/diagnostic.h"
#include "utf8.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

constexpr char TAB = '\t';
constexpr char LINE_FEED = '\n';
constexpr unsigned char FIRST_PRINTABLE = 0x20;
constexpr unsigned char DELETE = 0x7F;
constexpr std::uint32_t FIRST_C1 = 0x80;
constexpr std::uint32_t LAST_C1 = 0x9F;
constexpr std::size_t DIAGNOSTIC_FIELDS = 5;
constexpr std::size_t NOTE_FIELDS = 6;
constexpr std::size_t MORE_FIELDS = 2;
// `more\t<errors>\t<warnings>` of a validation report.
constexpr std::size_t REPORT_MORE_FIELDS = 3;
// The codes of section 10 that validation gives: CF-100 to CF-9999.
constexpr std::uint16_t FIRST_REPORT_CODE = 100;
constexpr std::uint16_t LAST_REPORT_CODE = 9999;
constexpr std::size_t CODE_BYTES = 6;  // CF-NNN
constexpr int HEX_BASE = 16;
constexpr std::size_t HEX_DIGITS = 2;
constexpr std::uint16_t DECIMAL_BASE = 10;
// A line or a column past this is not a place in any file the tree allows.
constexpr std::uint32_t MAX_PLACE = 100'000'000;
constexpr std::uint32_t REPLACEMENT = 0xFFFD;

// True for a code point that is written escaped: C0, DEL, C1.
[[nodiscard]] bool is_control(std::uint32_t code_point) noexcept {
    return code_point < FIRST_PRINTABLE || code_point == DELETE ||
           (code_point >= FIRST_C1 && code_point <= LAST_C1);
}

// The value of a lower-case hex digit, or nothing.
[[nodiscard]] std::optional<std::uint32_t> hex_digit(char digit) noexcept {
    if (digit >= '0' && digit <= '9') {
        return static_cast<std::uint32_t>(digit - '0');
    }
    if (digit >= 'a' && digit <= 'f') {
        return static_cast<std::uint32_t>(digit - 'a' + DECIMAL_BASE);
    }
    return std::nullopt;
}

// The character of a one-letter escape (`\\`, `\t`, `\n`, `\r`), or
// nothing.
[[nodiscard]] std::optional<char> simple_escape(char kind) noexcept {
    switch (kind) {
        case '\\':
            return '\\';
        case 't':
            return TAB;
        case 'n':
            return LINE_FEED;
        case 'r':
            return '\r';
        default:
            return std::nullopt;
    }
}

// The code point of `\xHH` at `field[index]`, or nothing if it is not one
// the format allows: only what must be escaped may be, and a tab, a line
// feed and a carriage return have their own escapes.
[[nodiscard]] std::optional<std::uint32_t> hex_escape(std::string_view field,
                                                      std::size_t index) {
    if (index + 2 + HEX_DIGITS > field.size() || field[index + 1] != 'x') {
        return std::nullopt;
    }
    const auto high = hex_digit(field[index + 2]);
    const auto low = hex_digit(field[index + 3]);
    if (!high || !low) {
        return std::nullopt;
    }
    const std::uint32_t code_point = (*high * HEX_BASE) + *low;
    if (!is_control(code_point) || code_point == TAB ||
        code_point == LINE_FEED || code_point == '\r') {
        return std::nullopt;
    }
    return code_point;
}

// Appends the escape at `field[index]` (a backslash) to `out`; the bytes it
// took, or 0 if it is not an escape of the format.
[[nodiscard]] std::size_t take_escape(std::string_view field, std::size_t index,
                                      std::string& out) {
    if (index + 1 >= field.size()) {
        return 0;
    }
    if (const std::optional<char> simple = simple_escape(field[index + 1])) {
        out.push_back(*simple);
        return 2;
    }
    const std::optional<std::uint32_t> code_point = hex_escape(field, index);
    if (!code_point) {
        return 0;
    }
    utf8::append(out, *code_point);
    return 2 + HEX_DIGITS;
}

// `field` with its escapes undone, or nothing if it holds a raw control
// character, invalid UTF-8 or an escape outside the format.
[[nodiscard]] std::optional<std::string> unescape(std::string_view field) {
    std::string out;
    out.reserve(field.size());
    std::size_t index = 0;
    while (index < field.size()) {
        const auto byte = static_cast<unsigned char>(field[index]);
        std::size_t taken = 0;
        if (byte >= utf8::CONTINUATION) {
            const auto sequence = utf8::decode(field, index);
            if (sequence && !is_control(sequence->second)) {
                out.append(field.substr(index, sequence->first));
                taken = sequence->first;
            }
        } else if (byte == '\\') {
            taken = take_escape(field, index, out);
        } else if (!is_control(byte)) {
            out.push_back(static_cast<char>(byte));
            taken = 1;
        }
        if (taken == 0) {
            return std::nullopt;
        }
        index += taken;
    }
    return out;
}

// A decimal number from 1 without leading zeros, at most MAX_PLACE, or 0
// for the text "0"; nothing otherwise.
[[nodiscard]] std::optional<std::uint32_t> place_number(
    std::string_view text) noexcept {
    if (text == "0") {
        return 0;
    }
    if (text.empty() || text.front() == '0' ||
        !std::ranges::all_of(
            text, [](char digit) { return digit >= '0' && digit <= '9'; })) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc() || value > MAX_PLACE) {
        return std::nullopt;
    }
    return value;
}

// The fields of `line`, split at tabs.
[[nodiscard]] std::vector<std::string_view> fields_of(std::string_view line) {
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find(TAB, start);
        fields.push_back(line.substr(start, tab - start));
        if (tab == std::string_view::npos) {
            return fields;
        }
        start = tab + 1;
    }
}

// Reads one check output; each method refuses with a reason.
class Reader {
public:
    Reader(bool report_mode, int exit_status,
           std::span<const std::string> files)
        : report_mode_(report_mode), exit_status_(exit_status), files_(files) {}

    [[nodiscard]] CheckParse run(std::string_view text) {
        if (exit_status_ != 0 && exit_status_ != 1) {
            return refuse(0, "the exit status is neither 0 nor 1");
        }
        if (text.size() > CHECK_OUTPUT_MAX_BYTES) {
            return refuse(0, "the output is over 1 MiB");
        }
        if (!text.empty() && text.back() != LINE_FEED) {
            return refuse(0, "the last line has no line feed");
        }
        std::size_t start = 0;
        while (start < text.size()) {
            ++line_number_;
            if (line_number_ > CHECK_OUTPUT_MAX_LINES) {
                return refuse(0, "the output has more than 10000 lines");
            }
            const std::size_t end = text.find(LINE_FEED, start);
            if (end + 1 - start > CHECK_OUTPUT_MAX_LINE_BYTES) {
                return refuse(line_number_, "the line is over 4 KiB");
            }
            if (const char* reason = take(text.substr(start, end - start))) {
                return refuse(line_number_, reason);
            }
            start = end + 1;
        }
        // A validation report may count errors it did not write.
        const bool any_error =
            wrote_error_ || (report_mode_ && output_.not_written > 0);
        if (exit_status_ == 1 && !any_error) {
            return refuse(0, "exit status 1 without an error line");
        }
        if (exit_status_ == 0 && any_error) {
            return refuse(0, "exit status 0 with an error line");
        }
        CheckParse parse;
        parse.ok = true;
        parse.output = std::move(output_);
        return parse;
    }

private:
    [[nodiscard]] static CheckParse refuse(std::size_t line,
                                           std::string_view reason) {
        CheckParse parse;
        parse.reason = line == 0 ? std::string(reason)
                                 : "line " + std::to_string(line) + ": " +
                                       std::string(reason);
        return parse;
    }

    // One line; a reason if it is refused.
    [[nodiscard]] const char* take(std::string_view line) {
        if (saw_more_) {
            return "a line after the line more";
        }
        const std::vector<std::string_view> fields = fields_of(line);
        if (fields.front() == "more") {
            return take_more(fields);
        }
        if (fields.front() == "note") {
            return take_note(fields);
        }
        return take_diagnostic(fields);
    }

    // A decimal count, from 0 without leading zeros; nothing if it is not.
    [[nodiscard]] static std::optional<std::uint64_t> count_of(
        std::string_view count) {
        std::uint64_t value = 0;
        const auto result =
            std::from_chars(count.data(), count.data() + count.size(), value);
        if (count.empty() || (count.front() == '0' && count.size() > 1) ||
            result.ec != std::errc() ||
            result.ptr != count.data() + count.size()) {
            return std::nullopt;
        }
        return value;
    }

    [[nodiscard]] const char* take_more(
        std::span<const std::string_view> fields) {
        if (report_mode_) {
            return take_report_more(fields);
        }
        if (fields.size() != MORE_FIELDS) {
            return "the line more has the wrong number of fields";
        }
        const std::optional<std::uint64_t> value = count_of(fields[1]);
        if (!value || *value == 0) {
            return "the count of the line more is not a number from 1";
        }
        saw_more_ = true;
        output_.not_written = *value;
        return nullptr;
    }

    // `more\t<errors>\t<warnings>`: the diagnostics of a validation report
    // that were not written, at least one.
    [[nodiscard]] const char* take_report_more(
        std::span<const std::string_view> fields) {
        if (fields.size() != REPORT_MORE_FIELDS) {
            return "the line more has the wrong number of fields";
        }
        const std::optional<std::uint64_t> errors = count_of(fields[1]);
        const std::optional<std::uint64_t> warnings = count_of(fields[2]);
        if (!errors || !warnings || (*errors == 0 && *warnings == 0)) {
            return "the counts of the line more are not numbers, or both 0";
        }
        saw_more_ = true;
        output_.not_written = *errors;
        output_.not_written_warnings = *warnings;
        return nullptr;
    }

    // `file`, `line` and `column` as a Location; a reason if refused.
    [[nodiscard]] const char* place(std::string_view file_field,
                                    std::string_view line_field,
                                    std::string_view column_field,
                                    Location& location) const {
        const std::optional<std::string> file = unescape(file_field);
        const auto line = place_number(line_field);
        const auto column = place_number(column_field);
        if (!file || !line || !column) {
            return "a file, line or column outside the format";
        }
        if (file->empty() != (*line == 0) || file->empty() != (*column == 0)) {
            return "a place without a file, or a file without a place";
        }
        if (!file->empty() &&
            std::ranges::find(files_, *file) == files_.end()) {
            return report_mode_ ? "a file that is not in the tree"
                                : "a file that is not in the expanded file";
        }
        location = Location{.file = *file, .line = *line, .column = *column};
        return nullptr;
    }

    [[nodiscard]] const char* take_note(
        std::span<const std::string_view> fields) {
        if (fields.size() != NOTE_FIELDS) {
            return "a note has the wrong number of fields";
        }
        if (output_.diagnostics.empty()) {
            return "a note before any diagnostic";
        }
        Diagnostic::Note note;
        const std::optional<std::string> kind = unescape(fields[1]);
        const std::optional<std::string> detail = unescape(fields[5]);
        if (!kind || kind->empty() || !detail) {
            return "a note's kind or detail outside the format";
        }
        if (const char* reason =
                place(fields[2], fields[3], fields[4], note.location)) {
            return reason;
        }
        note.kind = *kind;
        note.detail = *detail;
        output_.diagnostics.back().notes.push_back(std::move(note));
        return nullptr;
    }

    [[nodiscard]] const char* take_diagnostic(
        std::span<const std::string_view> fields) {
        if (fields.size() != DIAGNOSTIC_FIELDS) {
            return "a diagnostic has the wrong number of fields";
        }
        Diagnostic diagnostic;
        if (const char* reason = code(fields[0], diagnostic)) {
            return reason;
        }
        if (const char* reason =
                place(fields[1], fields[2], fields[3], diagnostic.location)) {
            return reason;
        }
        const std::optional<std::string> message = unescape(fields[4]);
        if (!message || message->empty()) {
            return "a message outside the format";
        }
        diagnostic.message = *message;
        output_.diagnostics.push_back(std::move(diagnostic));
        return nullptr;
    }

    // The code of a diagnostic; a reason if refused.
    [[nodiscard]] const char* code(std::string_view text,
                                   Diagnostic& diagnostic) {
        // Three or four digits (CF-1012 in a validation report, CW-1015 from
        // a check); which codes are taken is decided below, for a check by
        // `check_code_allowed`, which admits one code of four digits.
        const bool size_ok =
            text.size() == CODE_BYTES || text.size() == CODE_BYTES + 1;
        if (!size_ok ||
            (!text.starts_with("CF-") && !text.starts_with("CW-"))) {
            return "a code that is not CF-NNN(N) or CW-NNN(N)";
        }
        const std::string_view digits = text.substr(3);
        std::uint16_t number = 0;
        const auto result = std::from_chars(
            digits.data(), digits.data() + digits.size(), number);
        if (result.ec != std::errc() || digits.front() == '0' ||
            result.ptr != digits.data() + digits.size()) {
            return "a code that is not CF-NNN(N) or CW-NNN(N)";
        }
        const bool error = text[1] == 'F';
        if (report_mode_
                ? (number < FIRST_REPORT_CODE || number > LAST_REPORT_CODE)
                : !check_code_allowed(
                      number, error ? Severity::ERROR : Severity::WARNING)) {
            return report_mode_
                       ? "a code outside section 10"
                       : "a code outside the protocol's and the framework's";
        }
        if (error && wrote_warning_) {
            return "an error line after a warning line";
        }
        (error ? wrote_error_ : wrote_warning_) = true;
        diagnostic.severity = error ? Severity::ERROR : Severity::WARNING;
        diagnostic.code = number;
        return nullptr;
    }

    bool report_mode_;
    int exit_status_;
    std::span<const std::string> files_;
    CheckOutput output_;
    std::size_t line_number_ = 0;
    bool saw_more_ = false;
    bool wrote_error_ = false;
    bool wrote_warning_ = false;
};

// `text` escaped for a field.
[[nodiscard]] std::string escaped(std::string_view text) {
    static constexpr std::array<char, HEX_BASE> DIGITS{
        '0', '1', '2', '3', '4', '5', '6', '7',
        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    std::string out;
    std::size_t index = 0;
    while (index < text.size()) {
        const auto byte = static_cast<unsigned char>(text[index]);
        std::uint32_t code_point = byte;
        std::size_t length = 1;
        if (byte >= utf8::CONTINUATION) {
            const auto sequence = utf8::decode(text, index);
            if (!sequence) {
                // Not UTF-8: the byte as U+FFFD, so the line still reads.
                utf8::append(out, REPLACEMENT);
                ++index;
                continue;
            }
            length = sequence->first;
            code_point = sequence->second;
        }
        if (byte == '\\') {
            out += "\\\\";
        } else if (code_point == TAB) {
            out += "\\t";
        } else if (code_point == LINE_FEED) {
            out += "\\n";
        } else if (code_point == '\r') {
            out += "\\r";
        } else if (is_control(code_point)) {
            out += "\\x";
            out.push_back(DIGITS.at(code_point / HEX_BASE));
            out.push_back(DIGITS.at(code_point % HEX_BASE));
        } else {
            out.append(text.substr(index, length));
        }
        index += length;
    }
    return out;
}

// A place; no file is written as line and column 0.
[[nodiscard]] std::string place_text(const Location& location) {
    if (location.file.empty()) {
        return std::string(1, TAB) + "0" + TAB + "0";
    }
    return escaped(location.file) + TAB + std::to_string(location.line) + TAB +
           std::to_string(location.column);
}

}  // namespace

CheckParse parse_check_output(std::string_view text, int exit_status,
                              std::span<const std::string> files) {
    try {
        return Reader(false, exit_status, files).run(text);
    } catch (const std::bad_alloc&) {
        CheckParse parse;
        parse.reason = "no memory to read the output";
        return parse;
    }
}

std::string check_output_lines(const Diagnostic& diagnostic) {
    std::string out = code_text(diagnostic) + TAB +
                      place_text(diagnostic.location) + TAB +
                      escaped(diagnostic.message) + LINE_FEED;
    for (const Diagnostic::Note& note : diagnostic.notes) {
        out += "note";
        out += TAB;
        out += escaped(note.kind) + TAB + place_text(note.location) + TAB +
               escaped(note.detail) + LINE_FEED;
    }
    return out;
}

namespace {

// The mark after a field the validation child cut.
constexpr std::string_view REPORT_CUT_MARK = "...";
// The mark after a field a driver's check mode cut (the review of 8a-4,
// Q4): ASCII, so that it is never itself cut or escaped.
constexpr std::string_view CHECK_CUT_MARK = " [cut]";

// The longest prefix of the escaped field `text` that is at most `bytes`
// long and does not end inside an escape or a UTF-8 sequence, and `mark`
// after it when it was cut.
[[nodiscard]] std::string cut_escaped(const std::string& text,
                                      std::size_t bytes,
                                      std::string_view mark) {
    if (text.size() <= bytes) {
        return text;
    }
    std::size_t end = 0;
    std::size_t index = 0;
    while (index < text.size()) {
        std::size_t length = 1;
        if (text[index] == '\\') {
            length = index + 1 < text.size() && text[index + 1] == 'x'
                         ? 2 + HEX_DIGITS
                         : 2;
        } else if (static_cast<unsigned char>(text[index]) >=
                   utf8::CONTINUATION) {
            const auto sequence = utf8::decode(text, index);
            length = sequence ? sequence->first : 1;
        }
        if (index + length + mark.size() > bytes) {
            break;
        }
        index += length;
        end = index;
    }
    return text.substr(0, end) + std::string(mark);
}

// The lines of one diagnostic and its notes, each line within the 4 KiB of
// 13.1 and ending in its line feed: a message or a note's detail too long
// for its line is cut after it is escaped, with `mark` after it (the review
// of 102c-5: a long report must not become CF-1012).
[[nodiscard]] std::vector<std::string> bounded_line_list(
    const Diagnostic& diagnostic, std::string_view mark) {
    const auto fit = [mark](const std::string& head, const std::string& field) {
        // The line is head, the field and its line feed.
        const std::size_t room = CHECK_OUTPUT_MAX_LINE_BYTES - 1;
        return head.size() < room
                   ? head + cut_escaped(field, room - head.size(), mark)
                   : head;
    };
    std::vector<std::string> lines;
    lines.reserve(diagnostic.notes.size() + 1);
    lines.push_back(
        fit(code_text(diagnostic) + TAB + place_text(diagnostic.location) + TAB,
            escaped(diagnostic.message)) +
        LINE_FEED);
    for (const Diagnostic::Note& note : diagnostic.notes) {
        lines.push_back(fit(std::string("note") + TAB + escaped(note.kind) +
                                TAB + place_text(note.location) + TAB,
                            escaped(note.detail)) +
                        LINE_FEED);
    }
    return lines;
}

// The same lines, as one text.
[[nodiscard]] std::string bounded_lines(const Diagnostic& diagnostic,
                                        std::string_view mark) {
    std::string out;
    for (const std::string& line : bounded_line_list(diagnostic, mark)) {
        out += line;
    }
    return out;
}

// The first code of `report` a check may not give (13.1), 0 included, or
// none.
[[nodiscard]] std::optional<std::uint16_t> code_out_of_range(
    const Report& report) {
    for (const auto* list : {&report.errors, &report.warnings}) {
        for (const Diagnostic& diagnostic : *list) {
            if (!check_code_allowed(diagnostic.code, diagnostic.severity)) {
                return diagnostic.code;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

bool check_code_allowed(std::uint16_t code, Severity severity) noexcept {
    if (code >= CHECK_FIRST_FRAMEWORK_CODE &&
        code <= CHECK_LAST_PROTOCOL_CODE) {
        return true;
    }
    return severity == Severity::WARNING &&
           (code == CHECK_PACING_WARNING_CODE ||
            code == CHECK_LINE_TIME_WARNING_CODE ||
            code == CHECK_NO_PROBE_WARNING_CODE ||
            code == CHECK_UNIT_LIMITS_WARNING_CODE);
}

std::string validation_report_lines(const Report& report) {
    // Room for the line `more`, kept back from both bounds.
    constexpr std::size_t MORE_LINE_BYTES = 64;
    std::string out;
    std::size_t lines = 0;
    std::size_t errors = 0;
    std::size_t warnings = 0;
    bool full = false;
    const auto write = [&](const Diagnostic& diagnostic, std::size_t& kept) {
        if (full) {
            return;
        }
        const std::string text = bounded_lines(diagnostic, REPORT_CUT_MARK);
        const auto count =
            static_cast<std::size_t>(std::ranges::count(text, LINE_FEED));
        if (out.size() + text.size() + MORE_LINE_BYTES >
                CHECK_OUTPUT_MAX_BYTES ||
            lines + count + 1 > CHECK_OUTPUT_MAX_LINES) {
            full = true;
            return;
        }
        out += text;
        lines += count;
        ++kept;
    };
    for (const Diagnostic& error : report.errors) {
        write(error, errors);
    }
    for (const Diagnostic& warning : report.warnings) {
        write(warning, warnings);
    }
    const std::size_t more_errors = report.error_count - errors;
    const std::size_t more_warnings = report.warning_count - warnings;
    if (more_errors > 0 || more_warnings > 0) {
        out += "more" + std::string(1, TAB) + std::to_string(more_errors) +
               TAB + std::to_string(more_warnings) + LINE_FEED;
    }
    return out;
}

namespace {

// The lines of the check mode as they are written, within the reader's
// bounds with the room for `more` kept back (the review of 8a-4, Q4): the
// reader counts the notes and `more` in its lines and bytes.
class CheckWriter {
public:
    explicit CheckWriter(CheckLines& out) : out_(&out) {}

    // Writes `diagnostic` whole, or, for the first error, with the notes
    // that fit; past the bounds nothing more is written.
    void write(const Diagnostic& diagnostic, bool error) {
        if (full_) {
            return;
        }
        const std::vector<std::string> text =
            bounded_line_list(diagnostic, CHECK_CUT_MARK);
        std::size_t bytes = 0;
        for (const std::string& line : text) {
            bytes += line.size();
        }
        if (fits(bytes, text.size())) {
            append(text, text.size());
        } else {
            full_ = true;
            if (!error || out_->errors_written != 0) {
                return;
            }
            // The first error with as many of its notes as fit: its line
            // is at most 4 KiB and comes first, so it always fits.
            std::size_t kept = 0;
            std::size_t kept_bytes = 0;
            while (kept < text.size() &&
                   fits(kept_bytes + text[kept].size(), kept + 1)) {
                kept_bytes += text[kept].size();
                ++kept;
            }
            append(text, kept);
            out_->notes_left_out = text.size() - kept;
        }
        ++written_;
        if (error) {
            ++out_->errors_written;
        }
    }

    [[nodiscard]] std::uint64_t written() const { return written_; }

private:
    // Room for the line `more\t<n>`.
    static constexpr std::size_t MORE_LINE_BYTES = 32;

    [[nodiscard]] bool fits(std::size_t bytes, std::size_t count) const {
        return out_->text.size() + bytes + MORE_LINE_BYTES <
                   CHECK_OUTPUT_MAX_BYTES &&
               lines_ + count + 1 < CHECK_OUTPUT_MAX_LINES;
    }

    void append(const std::vector<std::string>& text, std::size_t count) {
        for (std::size_t index = 0; index < count; ++index) {
            out_->text += text[index];
        }
        lines_ += count;
    }

    CheckLines* out_;
    std::size_t lines_ = 0;
    std::uint64_t written_ = 0;
    bool full_ = false;
};

}  // namespace

CheckLines check_mode_lines(const Report& report) {
    CheckLines out;
    out.code_out_of_range = code_out_of_range(report);
    if (out.code_out_of_range.has_value()) {
        return out;
    }
    CheckWriter writer(out);
    for (const Diagnostic& error : report.errors) {
        writer.write(error, true);
    }
    for (const Diagnostic& warning : report.warnings) {
        writer.write(warning, false);
    }
    const std::uint64_t all =
        static_cast<std::uint64_t>(report.error_count) + report.warning_count;
    out.not_written = all > writer.written() ? all - writer.written() : 0;
    if (out.not_written > 0) {
        out.text += "more" + std::string(1, TAB) +
                    std::to_string(out.not_written) + LINE_FEED;
    }
    return out;
}

ReportParse parse_validation_report(std::string_view text, int exit_status,
                                    std::span<const std::string> files) {
    ReportParse parse;
    try {
        CheckParse read = Reader(true, exit_status, files).run(text);
        if (!read.ok) {
            parse.reason = std::move(read.reason);
            return parse;
        }
        for (Diagnostic& diagnostic : read.output.diagnostics) {
            (diagnostic.severity == Severity::ERROR ? parse.report.errors
                                                    : parse.report.warnings)
                .push_back(std::move(diagnostic));
        }
        parse.report.error_count =
            parse.report.errors.size() +
            static_cast<std::size_t>(read.output.not_written);
        parse.report.warning_count =
            parse.report.warnings.size() +
            static_cast<std::size_t>(read.output.not_written_warnings);
        parse.ok = true;
        return parse;
    } catch (const std::bad_alloc&) {
        parse.reason = "no memory to read the report";
        return parse;
    }
}

}  // namespace scada::conf
