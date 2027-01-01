#ifndef SCADA_CONF_CHECK_OUTPUT_H
#define SCADA_CONF_CHECK_OUTPUT_H

// The standard output of a protocol's check mode (configuration schemas
// 13.1), read as outside input: a strict line parser with fixed bounds.
//
// The output is UTF-8 lines, each ending in a line feed:
//
//   <code>\t<file>\t<line>\t<column>\t<message>      a diagnostic
//   note\t<kind>\t<file>\t<line>\t<column>\t<detail>  a note of the one before
//   more\t<n>                                         n diagnostics not written
//
// - `code` is `CF-NNN` or `CW-NNN`, in the protocol's range (650 to 699) or
//   the shared driver framework's (641 to 649, 10.6), or one of the three
//   warnings of 10.6 a check also gives, CW-606 and CW-608 (CS 0.29,
//   D-341) and CW-609 (D-366). Every CF line comes before every CW line.
// - `file` is a name of the expanded file's `files` table, or empty for no
//   place, with `line` and `column` then both `0`; otherwise both are
//   decimal numbers from 1, without leading zeros.
// - `message` and a note's `kind` are not empty; a note's `detail` may be.
// - In `file`, `message`, `kind` and `detail`, a backslash, a tab, a line
//   feed, a carriage return and every other C0 control character, DEL and
//   C1 control character are escaped: `\\`, `\t`, `\n`, `\r`, and `\xHH`
//   (two lower-case hex digits) for the code point U+00HH. Those characters
//   never appear raw, and no other escape is accepted, so no line or field
//   can be forged.
// - A note follows a diagnostic or another note. `more` is the last line if
//   present, with n from 1; notes are not counted in it.
// - Exit 0 has no CF line; exit 1 has at least one written. Exit 2 (could
//   not run), any other status or a signal is CF-1012 whatever was written;
//   the caller decides that before the parser runs.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "scada/conf/diagnostic.h"

namespace scada::conf {

// The bounds of 13.1.
inline constexpr std::size_t CHECK_OUTPUT_MAX_BYTES = std::size_t{1} << 20U;
inline constexpr std::size_t CHECK_OUTPUT_MAX_LINES = 10'000;
// A line with its line feed.
inline constexpr std::size_t CHECK_OUTPUT_MAX_LINE_BYTES = 4096;

// The codes a check may give: the shared driver framework's and the
// protocol's (10.6, 13.1).
inline constexpr std::uint16_t CHECK_FIRST_FRAMEWORK_CODE = 641;
inline constexpr std::uint16_t CHECK_LAST_FRAMEWORK_CODE = 649;
inline constexpr std::uint16_t CHECK_FIRST_PROTOCOL_CODE = 650;
inline constexpr std::uint16_t CHECK_LAST_PROTOCOL_CODE = 699;
// The three warnings of 10.6 a check also gives, by name and as warnings
// only (CS 0.29, 13.1; D-341, D-366): a poll group its pacing or its line
// cannot serve in its period; a device no request can probe without a
// side effect.
inline constexpr std::uint16_t CHECK_PACING_WARNING_CODE = 606;
inline constexpr std::uint16_t CHECK_LINE_TIME_WARNING_CODE = 608;
inline constexpr std::uint16_t CHECK_NO_PROBE_WARNING_CODE = 609;
// CW-1015 from `scada-io --check` (CS 0.yy; #107 107-e2b, D-415): a tree
// that needs more file descriptors than the unit this build installs
// allows. As a warning only.
inline constexpr std::uint16_t CHECK_UNIT_LIMITS_WARNING_CODE = 1015;

// True when a check may give `code` with `severity` (13.1): CF or CW from
// 641 to 699, or CW-606, CW-608, CW-609 or CW-1015. Anything else means the
// check could not run.
[[nodiscard]] bool check_code_allowed(std::uint16_t code,
                                      Severity severity) noexcept;

// What a check reported.
struct CheckOutput {
    // In the order written; notes attached to their diagnostic.
    std::vector<Diagnostic> diagnostics;
    // The diagnostics the check counted but did not write (`more`); in a
    // validation report, the errors.
    std::uint64_t not_written = 0;
    // In a validation report, the warnings not written.
    std::uint64_t not_written_warnings = 0;
};

// The result of reading a check's output: the output, or why it is
// refused (CF-1012 with this reason).
struct CheckParse {
    bool ok = false;
    CheckOutput output;
    std::string reason;
};

// Reads `text`, the standard output of a check that exited with
// `exit_status` (0 or 1; anything else is refused), against the names of
// the expanded file's `files` table. Refuses the whole output at the first
// thing outside the format or its bounds, with the line number in the
// reason. Allocates in proportion to `text`, which is at most
// CHECK_OUTPUT_MAX_BYTES (more is refused before anything is kept), and
// throws nothing: memory that runs out is a refusal too.
[[nodiscard]] CheckParse parse_check_output(std::string_view text,
                                            int exit_status,
                                            std::span<const std::string> files);

// The line form of one diagnostic and its notes, escaped as above, each
// line with its line feed: what a check mode writes (13.1), and what the
// tests and the test checker use. `file` names must be from the `files`
// table for the result to be read back.
[[nodiscard]] std::string check_output_lines(const Diagnostic& diagnostic);

// The report of the validation child (13.1, "The validation child"; the
// review of 102c-5): the same line form, read by the same parser, with
// three differences:
// - a code is any of section 10, CF-100 to CF-9999 or CW-100 to CW-9999;
// - a place is a file of the tree that root scanned itself;
// - the last line, if there is one, is `more\t<errors>\t<warnings>`, the
//   diagnostics counted but not written, not both 0.
// Exit 1 has at least one error, written or counted; exit 0 none. Errors
// come before warnings, each in the order of section 1.4, notes after their
// diagnostic.
struct ReportParse {
    bool ok = false;
    Report report;
    std::string reason;
};
[[nodiscard]] ReportParse parse_validation_report(
    std::string_view text, int exit_status, std::span<const std::string> files);

// The lines of `report`, within the bounds of 13.1, for the validation
// child: its errors, then its warnings, each diagnostic with its notes and
// none cut in two; it stops before the next diagnostic would pass 1 MiB or
// 10,000 lines and ends with the line `more` for what it did not write. A
// message or a note's detail too long for a line of 4 KiB is cut, with
// `...` after it. So a long report is never refused for its length.
[[nodiscard]] std::string validation_report_lines(const Report& report);

// The standard output of a driver's check mode (13.1), within its bounds
// and strictly below the reader's (the review of 8a-4, Q4): the errors of
// `report`, then its warnings, each diagnostic with its notes and none cut
// in two; it stops before the next diagnostic would reach 1 MiB or 10,000
// lines with the room for `more` kept, and ends with `more\t<n>` for every
// diagnostic it did not write, those `report` only counted included. A
// message or a note's detail too long for a line of 4 KiB is cut after it
// is escaped, at an escape and UTF-8 boundary, with ` [cut]` after it.
// The first error is always written, so that exit 1 has its error line
// (13.1): if it does not fit with its notes, it is written with as many of
// its notes as fit, and the rest of its notes are left out (the review of
// PR 260). Places are written as `report` has them, at names of the files
// table. Every code `report` lists is checked against the codes a check
// may give (`check_code_allowed`, 13.1); with one outside them nothing is
// written, and the check exits 2.
struct CheckLines {
    std::string text;
    // The errors written: exit 1 needs at least one (13.1).
    std::uint64_t errors_written = 0;
    // The n of `more`; 0: no such line.
    std::uint64_t not_written = 0;
    // The notes of the first error left out so that it fits.
    std::uint64_t notes_left_out = 0;
    // The first code of `report` a check may not give
    // (`check_code_allowed`), 0 included (the review of PR 260), or none;
    // with one, `text` is empty.
    std::optional<std::uint16_t> code_out_of_range;
};
[[nodiscard]] CheckLines check_mode_lines(const Report& report);

}  // namespace scada::conf

#endif  // SCADA_CONF_CHECK_OUTPUT_H
