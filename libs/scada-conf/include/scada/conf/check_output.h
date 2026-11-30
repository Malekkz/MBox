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
//   the shared driver framework's (641 to 649, 10.6). Every CF line comes
//   before every CW line.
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

// What a check reported.
struct CheckOutput {
    // In the order written; notes attached to their diagnostic.
    std::vector<Diagnostic> diagnostics;
    // The diagnostics the check counted but did not write (`more`).
    std::uint64_t not_written = 0;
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

}  // namespace scada::conf

#endif  // SCADA_CONF_CHECK_OUTPUT_H
