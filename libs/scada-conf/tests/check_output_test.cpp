// The reader of a check mode's standard output (configuration schemas 13.1):
// every rule at its edge, and the round trip with the writer.

#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

// The names of the expanded file's `files` table.
const std::vector<std::string>& files() {
    static const std::vector<std::string> NAMES{
        "drivers/modbus/line1.yaml", "templates/meter.yaml", "areas.yaml"};
    return NAMES;
}

constexpr std::uint16_t FIRST_FRAMEWORK = CHECK_FIRST_FRAMEWORK_CODE;
constexpr std::uint16_t LAST_PROTOCOL = CHECK_LAST_PROTOCOL_CODE;
constexpr std::uint16_t A_PROTOCOL_CODE = 650;
constexpr std::uint32_t LINE_TWELVE = 12;
constexpr std::uint32_t COLUMN_FIVE = 5;
constexpr std::uint32_t LINE_NINE = 9;

CheckParse parse(std::string_view text, int exit_status = 1) {
    return parse_check_output(text, exit_status, files());
}

// True if `text` is refused, with `reason` in its reason.
::testing::AssertionResult refused(std::string_view text, int exit_status = 1,
                                   std::string_view reason = {}) {
    const CheckParse result = parse(text, exit_status);
    if (result.ok) {
        return ::testing::AssertionFailure() << "accepted: " << text;
    }
    if (result.reason.find(reason) == std::string::npos) {
        return ::testing::AssertionFailure() << "reason: " << result.reason;
    }
    return ::testing::AssertionSuccess();
}

constexpr std::string_view ERROR_LINE =
    "CF-650\tdrivers/modbus/line1.yaml\t12\t5\tno block plan\n";
constexpr std::string_view WARNING_LINE =
    "CW-650\tdrivers/modbus/line1.yaml\t3\t1\tslow device\n";

TEST(CheckOutput, NothingWrittenWithExitZeroIsAccepted) {
    const CheckParse result = parse("", 0);
    ASSERT_TRUE(result.ok) << result.reason;
    EXPECT_TRUE(result.output.diagnostics.empty());
    EXPECT_EQ(result.output.not_written, 0U);
}

TEST(CheckOutput, ADiagnosticWithNotesAndMore) {
    const std::string text =
        std::string(ERROR_LINE) +
        "note\ttemplate\ttemplates/meter.yaml\t6\t3\tpoint flow\n"
        "note\tarea\tareas.yaml\t2\t3\t\n" +
        std::string(WARNING_LINE) + "CW-641\t\t0\t0\tframework warning\n" +
        "more\t7\n";
    const CheckParse result = parse(text);
    ASSERT_TRUE(result.ok) << result.reason;
    ASSERT_EQ(result.output.diagnostics.size(), 3U);
    const Diagnostic& first = result.output.diagnostics[0];
    EXPECT_EQ(first.severity, Severity::ERROR);
    EXPECT_EQ(first.code, A_PROTOCOL_CODE);
    EXPECT_EQ(first.location, (Location{.file = "drivers/modbus/line1.yaml",
                                        .line = LINE_TWELVE,
                                        .column = COLUMN_FIVE}));
    EXPECT_EQ(first.message, "no block plan");
    ASSERT_EQ(first.notes.size(), 2U);
    EXPECT_EQ(first.notes[0].kind, "template");
    EXPECT_EQ(first.notes[0].detail, "point flow");
    EXPECT_EQ(first.notes[1].detail, "");
    EXPECT_EQ(result.output.diagnostics[2].code, FIRST_FRAMEWORK);
    // No place: an empty file, line and column 0.
    EXPECT_EQ(result.output.diagnostics[2].location,
              (Location{.file = "", .line = 0, .column = 0}));
    EXPECT_EQ(result.output.not_written, 7U);
}

// Every character that must be escaped, and others that need not be, read
// back as written.
TEST(CheckOutput, TheWriterAndTheReaderAgree) {
    Diagnostic diagnostic;
    diagnostic.severity = Severity::ERROR;
    diagnostic.code = LAST_PROTOCOL;
    diagnostic.location = {
        .file = "templates/meter.yaml", .line = 1, .column = 1};
    diagnostic.message = std::string("tab\t lf\n cr\r back\\ nul") + '\0' +
                         "\x01 del\x7f c1\xc2\x85\xc2\x9f e\xc3\xa9 \\x41 \\n";
    diagnostic.notes.push_back(
        {.kind = "tem\tplate",
         .location = {.file = "areas.yaml", .line = LINE_NINE, .column = 2},
         .detail = "\x1b[31m"});
    const std::string text = check_output_lines(diagnostic);
    EXPECT_EQ(std::count(text.begin(), text.end(), '\n'), 2);
    const CheckParse result = parse(text);
    ASSERT_TRUE(result.ok) << result.reason << "\n" << text;
    ASSERT_EQ(result.output.diagnostics.size(), 1U);
    const Diagnostic& back = result.output.diagnostics[0];
    EXPECT_EQ(back.message, diagnostic.message);
    EXPECT_EQ(back.location, diagnostic.location);
    ASSERT_EQ(back.notes.size(), 1U);
    EXPECT_EQ(back.notes[0].kind, diagnostic.notes[0].kind);
    EXPECT_EQ(back.notes[0].detail, diagnostic.notes[0].detail);
}

TEST(CheckOutput, NoPlaceIsWrittenAsLineAndColumnZero) {
    Diagnostic diagnostic;
    diagnostic.severity = Severity::WARNING;
    diagnostic.code = FIRST_FRAMEWORK;
    diagnostic.message = "m";
    EXPECT_EQ(check_output_lines(diagnostic), "CW-641\t\t0\t0\tm\n");
    EXPECT_TRUE(parse(check_output_lines(diagnostic), 0).ok);
}

TEST(CheckOutput, TheExitStatusMustAgreeWithTheLines) {
    EXPECT_TRUE(refused(ERROR_LINE, 0, "exit status 0 with an error"));
    EXPECT_TRUE(refused(WARNING_LINE, 1, "exit status 1 without an error"));
    EXPECT_TRUE(refused("", 1, "exit status 1 without an error"));
    // `more` after warnings alone does not stand for an error.
    EXPECT_TRUE(refused(std::string(WARNING_LINE) + "more\t3\n", 1));
    EXPECT_TRUE(parse(WARNING_LINE, 0).ok);
    EXPECT_TRUE(refused("", 2, "neither 0 nor 1"));
    EXPECT_TRUE(refused("", -1, "neither 0 nor 1"));
}

TEST(CheckOutput, ErrorsComeBeforeWarnings) {
    EXPECT_TRUE(parse(std::string(ERROR_LINE) + std::string(WARNING_LINE)).ok);
    EXPECT_TRUE(refused(std::string(WARNING_LINE) + std::string(ERROR_LINE), 1,
                        "line 2: an error line after a warning line"));
}

TEST(CheckOutput, CodesInTheirRangesOnly) {
    for (const std::string_view code :
         {"CF-641", "CF-649", "CF-650", "CF-699"}) {
        EXPECT_TRUE(parse(std::string(code) + "\t\t0\t0\tm\n").ok) << code;
    }
    for (const std::string_view code :
         {"CF-640", "CF-700", "CF-101", "CF-1012", "CF-65", "CF-6500", "cf-650",
          "CX-650", "CF 650", "CF-65a", "CF-+65", "CF-0650"}) {
        EXPECT_TRUE(refused(std::string(code) + "\t\t0\t0\tm\n")) << code;
    }
}

// CW-606, CW-608 and CW-609 are read by name and as warnings only (CS 0.29,
// 13.1; D-341, D-366): their CF twins and their neighbours stay outside, so
// that no other code of section 10 comes in with them.
TEST(CheckOutput, CW606AndCW608AreReadAsWarnings) {
    for (const std::string_view code : {"CW-606", "CW-608", "CW-609"}) {
        const CheckParse read = parse(std::string(code) + "\t\t0\t0\tm\n", 0);
        ASSERT_TRUE(read.ok) << code << ": " << read.reason;
        ASSERT_EQ(read.output.diagnostics.size(), 1U);
        EXPECT_EQ(read.output.diagnostics.front().severity, Severity::WARNING);
    }
}

TEST(CheckOutput, TheTwinsAndNeighboursOfCW606AndCW608AreRefused) {
    for (const std::string_view code :
         {"CF-606", "CF-608", "CF-609", "CW-605", "CW-607", "CW-610", "CW-600",
          "CW-640", "CW-700"}) {
        const std::string text = std::string(code) + "\t\t0\t0\tm\n";
        EXPECT_TRUE(refused(text, 0)) << code;
        EXPECT_TRUE(refused(text, 1)) << code;
    }
}

// CW-1015 from scada-io's check (CS 0.xx; #107 107-e2b, D-414): read as a
// warning; its CF twin and its neighbours stay outside.
TEST(CheckOutput, CW1015IsReadAsAWarning) {
    const CheckParse read = parse("CW-1015\t\t0\t0\tm\n", 0);
    ASSERT_TRUE(read.ok) << read.reason;
    ASSERT_EQ(read.output.diagnostics.size(), 1U);
    EXPECT_EQ(read.output.diagnostics.front().severity, Severity::WARNING);
    EXPECT_TRUE(check_code_allowed(1015, Severity::WARNING));
    EXPECT_FALSE(check_code_allowed(1015, Severity::ERROR));
}

TEST(CheckOutput, TheNeighboursOfCW1015AreRefused) {
    for (const std::string_view code : {"CF-1015", "CW-1014", "CW-1016"}) {
        const std::string text = std::string(code) + "\t\t0\t0\tm\n";
        EXPECT_TRUE(refused(text, 0)) << code;
        EXPECT_TRUE(refused(text, 1)) << code;
    }
}

TEST(CheckOutput, CheckCodeAllowedNamesTwoWarnings) {
    EXPECT_TRUE(check_code_allowed(606, Severity::WARNING));
    EXPECT_TRUE(check_code_allowed(608, Severity::WARNING));
    EXPECT_TRUE(check_code_allowed(609, Severity::WARNING));
    EXPECT_FALSE(check_code_allowed(606, Severity::ERROR));
    EXPECT_FALSE(check_code_allowed(608, Severity::ERROR));
    EXPECT_FALSE(check_code_allowed(609, Severity::ERROR));
    EXPECT_FALSE(check_code_allowed(607, Severity::WARNING));
    EXPECT_FALSE(check_code_allowed(610, Severity::WARNING));
    EXPECT_TRUE(check_code_allowed(641, Severity::ERROR));
    EXPECT_TRUE(check_code_allowed(699, Severity::WARNING));
    EXPECT_FALSE(check_code_allowed(640, Severity::WARNING));
    EXPECT_FALSE(check_code_allowed(700, Severity::WARNING));
}

// A diagnostic line at `file`, `row` and `column`.
std::string line(std::string_view file, std::string_view row,
                 std::string_view column) {
    return "CF-650\t" + std::string(file) + "\t" + std::string(row) + "\t" +
           std::string(column) + "\tm\n";
}

TEST(CheckOutput, PlacesInTheExpandedFileOnly) {
    EXPECT_TRUE(parse(line("areas.yaml", "1", "1")).ok);
    EXPECT_TRUE(parse(line("areas.yaml", "100000000", "100000000")).ok);
    EXPECT_TRUE(refused(line("other.yaml", "1", "1"), 1, "not in the"));
    EXPECT_TRUE(refused(line("/etc/shadow", "1", "1")));
}

TEST(CheckOutput, NoFileIsNoPlaceAndAFileHasOne) {
    EXPECT_TRUE(refused(line("areas.yaml", "0", "1"), 1, "without a place"));
    EXPECT_TRUE(refused(line("areas.yaml", "1", "0")));
    EXPECT_TRUE(refused(line("", "1", "1"), 1, "without a place"));
    EXPECT_TRUE(refused(line("", "0", "1")));
}

TEST(CheckOutput, LinesAndColumnsAreDecimalFromOne) {
    for (const std::string_view bad :
         {"01", "-1", "+1", "1.0", "", " 1", "100000001", "4294967296"}) {
        EXPECT_TRUE(refused(line("areas.yaml", bad, "1"))) << bad;
        EXPECT_TRUE(refused(line("areas.yaml", "1", bad))) << bad;
    }
}

TEST(CheckOutput, FieldsAreCountedExactly) {
    EXPECT_TRUE(refused("CF-650\t\t0\t0\n", 1, "wrong number of fields"));
    EXPECT_TRUE(refused("CF-650\t\t0\t0\tm\tx\n", 1, "wrong number"));
    EXPECT_TRUE(refused("CF-650\t\t0\t0\t\n", 1, "a message outside"));
    EXPECT_TRUE(refused("\n"));
}

TEST(CheckOutput, OnlyTheFormatsEscapes) {
    const auto with = [](std::string_view message) {
        return "CF-650\t\t0\t0\t" + std::string(message) + "\n";
    };
    for (const std::string_view good :
         {"\\\\", "\\t", "\\n", "\\r", "\\x00", "\\x1f", "\\x7f", "\\x80",
          "\\x9f", "e\xc3\xa9"}) {
        EXPECT_TRUE(parse(with(good)).ok) << good;
    }
    // A bidirectional control is not a control character of the format; the
    // report makes it printable (D-110).
    const std::string right_to_left{'\xe2', '\x80', '\xae'};
    EXPECT_TRUE(parse(with(right_to_left)).ok);
    for (const std::string_view bad :
         {"\\", "a\\", "\\q", "\\x41", "\\x20", "\\xa0", "\\x09", "\\x0a",
          "\\x0d", "\\x1F", "\\x7F", "\\x8", "\\x", "\\u0001"}) {
        EXPECT_TRUE(refused(with(bad))) << bad;
    }
}

// A raw control character, a raw C1 character or bytes that are not
// UTF-8 refuse the line.
TEST(CheckOutput, RawControlsAndBadUtf8AreRefused) {
    const auto with = [](std::string_view message) {
        return "CF-650\t\t0\t0\t" + std::string(message) + "\n";
    };
    for (const std::string_view bad :
         {std::string_view("a\rb"),
          std::string_view("a\x01"
                           "b",
                           3),
          std::string_view("\x7f"), std::string_view("\xc2\x85"),
          std::string_view("\xc2\x9f"), std::string_view("\xff"),
          std::string_view("\xc3"), std::string_view("\xc0\xaf"),
          std::string_view("\xed\xa0\x80"), std::string_view("a\0b", 3)}) {
        EXPECT_TRUE(refused(with(bad))) << bad.size();
    }
}

TEST(CheckOutput, NotesFollowADiagnostic) {
    const std::string note = "note\ttemplate\ttemplates/meter.yaml\t6\t3\t\n";
    EXPECT_TRUE(refused(note, 1, "line 1: a note before any diagnostic"));
    EXPECT_TRUE(refused(std::string(ERROR_LINE) + "note\t\t\t0\t0\t\n", 1,
                        "kind or detail"));
    EXPECT_TRUE(refused(std::string(ERROR_LINE) + "note\tt\t\t0\t0\n", 1,
                        "wrong number of fields"));
    EXPECT_TRUE(refused(std::string(ERROR_LINE) + "note\tt\tx.yaml\t1\t1\t\n",
                        1, "not in the"));
    EXPECT_TRUE(refused(std::string(ERROR_LINE) + "more\t1\n" + note, 1,
                        "after the line more"));
}

TEST(CheckOutput, MoreIsLastAndCountsFromOne) {
    EXPECT_TRUE(
        parse(std::string(ERROR_LINE) + "more\t18446744073709551615\n").ok);
    for (const std::string_view bad :
         {"more\t0\n", "more\t01\n", "more\t\n", "more\n", "more\t1\t2\n",
          "more\t-1\n", "more\t18446744073709551616\n", "more\t1x\n"}) {
        EXPECT_TRUE(refused(std::string(ERROR_LINE) + std::string(bad))) << bad;
    }
    EXPECT_TRUE(
        refused(std::string(ERROR_LINE) + "more\t1\n" + std::string(ERROR_LINE),
                1, "after the line more"));
}

TEST(CheckOutput, TheLastLineEndsInALineFeed) {
    const std::string_view cut = ERROR_LINE.substr(0, ERROR_LINE.size() - 1);
    EXPECT_TRUE(refused(cut, 1, "no line feed"));
}

// 4 KiB with its line feed is a line; one byte more is not.
TEST(CheckOutput, ALineAtItsLimit) {
    const std::string start = "CF-650\t\t0\t0\t";
    const std::string at_limit =
        start +
        std::string(CHECK_OUTPUT_MAX_LINE_BYTES - start.size() - 1, 'm') + "\n";
    ASSERT_EQ(at_limit.size(), CHECK_OUTPUT_MAX_LINE_BYTES);
    EXPECT_TRUE(parse(at_limit).ok);
    const std::string over = start + "m" + at_limit.substr(start.size());
    EXPECT_TRUE(refused(over, 1, "line 1: the line is over 4 KiB"));
}

TEST(CheckOutput, TheLineAndByteLimits) {
    std::string lines;
    for (std::size_t i = 0; i < CHECK_OUTPUT_MAX_LINES; ++i) {
        lines += ERROR_LINE;
    }
    EXPECT_TRUE(parse(lines).ok);
    EXPECT_TRUE(
        refused(lines + std::string(ERROR_LINE), 1, "more than 10000 lines"));
    const std::string big(CHECK_OUTPUT_MAX_BYTES + 1, 'x');
    EXPECT_TRUE(refused(big, 1, "over 1 MiB"));
}

// --- The validation child's report (the review of 102c-5) -----------------

constexpr std::uint16_t COULD_NOT_RUN = 1012;
constexpr std::uint16_t A_TREE_CODE = 101;
constexpr std::uint16_t A_WARNING_CODE = 510;
constexpr std::size_t ERRORS_COUNTED = 9;

ReportParse report(std::string_view text, int exit_status = 1) {
    return parse_validation_report(text, exit_status, files());
}

Diagnostic error_at(std::uint16_t code, std::string message) {
    return Diagnostic{
        .severity = Severity::ERROR,
        .code = code,
        .location = {.file = "areas.yaml", .line = 2, .column = 3},
        .message = std::move(message),
        .notes = {}};
}

// Any code of section 10, CF-1012 included; not a check's range only.
TEST(ValidationReport, AnyCodeOfSectionTen) {
    EXPECT_TRUE(report("CF-1012\tareas.yaml\t1\t1\tx\n").ok);
    EXPECT_TRUE(report("CF-100\tareas.yaml\t1\t1\tx\n").ok);
    EXPECT_TRUE(report("CF-9999\tareas.yaml\t1\t1\tx\n").ok);
    EXPECT_FALSE(report("CF-099\tareas.yaml\t1\t1\tx\n").ok);
    EXPECT_FALSE(report("CF-0100\tareas.yaml\t1\t1\tx\n").ok);
    EXPECT_FALSE(report("CF-10000\tareas.yaml\t1\t1\tx\n").ok);
    // A check's output keeps its three digits and its range.
    EXPECT_TRUE(refused("CF-1012\tareas.yaml\t1\t1\tx\n"));
}

// A place in a file root did not scan is refused.
TEST(ValidationReport, APlaceIsAFileOfTheTree) {
    const ReportParse result = report("CF-101\tother.yaml\t1\t1\tx\n");
    EXPECT_FALSE(result.ok);
    EXPECT_NE(result.reason.find("not in the tree"), std::string::npos)
        << result.reason;
}

// `more` with errors and warnings not written: counted, not both 0, the
// errors alone enough for exit 1.
TEST(ValidationReport, TheLineMoreCountsBoth) {
    ReportParse result = report(
        "CF-101\tareas.yaml\t1\t1\tx\nCW-510\tareas.yaml\t2\t1\ty\n"
        "more\t4\t7\n");
    ASSERT_TRUE(result.ok) << result.reason;
    EXPECT_EQ(result.report.error_count, 5U);
    EXPECT_EQ(result.report.warning_count, 8U);
    result = report("more\t2\t0\n");
    ASSERT_TRUE(result.ok) << result.reason;
    EXPECT_EQ(result.report.error_count, 2U);
    EXPECT_FALSE(report("more\t2\t0\n", 0).ok);
    EXPECT_TRUE(report("more\t0\t3\n", 0).ok);
    EXPECT_FALSE(report("more\t0\t0\n", 0).ok);
    EXPECT_FALSE(report("more\t01\t0\n").ok);
    EXPECT_FALSE(report("more\t2\n").ok);
}

// Exit 0 has no error; exit 1 at least one.
TEST(ValidationReport, TheExitStatusAgreesWithTheReport) {
    EXPECT_FALSE(report("CF-101\tareas.yaml\t1\t1\tx\n", 0).ok);
    EXPECT_FALSE(report("CW-510\tareas.yaml\t1\t1\tx\n", 1).ok);
    EXPECT_TRUE(report("", 0).ok);
    EXPECT_FALSE(report("", 2).ok);
}

// The writer's lines read back to the same report, notes and counts
// included.
TEST(ValidationReport, TheRoundTrip) {
    Report written;
    Diagnostic first = error_at(COULD_NOT_RUN, "validation could not run: x");
    first.notes.push_back(
        {.kind = "template",
         .location = {.file = "templates/meter.yaml", .line = 4, .column = 1},
         .detail = "point a\tb"});
    written.errors.push_back(first);
    written.errors.push_back(error_at(A_TREE_CODE, "second"));
    written.warnings.push_back(Diagnostic{.severity = Severity::WARNING,
                                          .code = A_WARNING_CODE,
                                          .location = {},
                                          .message = "no place",
                                          .notes = {}});
    written.error_count = ERRORS_COUNTED;
    written.warning_count = 1;
    const ReportParse back = report(validation_report_lines(written));
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.report.errors.size(), 2U);
    EXPECT_EQ(back.report.error_count, ERRORS_COUNTED);
    EXPECT_EQ(back.report.warning_count, 1U);
    EXPECT_EQ(format(back.report.errors.front()), format(first));
}

// A long report is never refused for its length: messages cut to fit a
// line of 4 KiB, escapes and UTF-8 kept whole, and the writer stops before
// 1 MiB, counting the rest in `more`.
TEST(ValidationReport, ALongReportStaysWithinTheBounds) {
    constexpr std::size_t KEPT = 1000;
    constexpr std::size_t LONG = 5000;
    Report written;
    std::string message;
    for (std::size_t i = 0; message.size() < LONG; ++i) {
        message += i % 2 == 0 ? "\t" : "\xc3\xa9";
    }
    for (std::size_t i = 0; i < KEPT; ++i) {
        written.errors.push_back(error_at(A_TREE_CODE, message));
    }
    written.error_count = KEPT + 1;
    const std::string text = validation_report_lines(written);
    EXPECT_LE(text.size(), CHECK_OUTPUT_MAX_BYTES);
    const ReportParse back = report(text);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_LT(back.report.errors.size(), KEPT);
    EXPECT_EQ(back.report.error_count, KEPT + 1);
    EXPECT_TRUE(back.report.errors.front().message.ends_with("..."));
}

// Lines, not bytes: notes take lines, and the writer stops before 10,000.
TEST(ValidationReport, ManyNotesStayWithinTheLines) {
    constexpr std::size_t KEPT = 1000;
    constexpr std::size_t NOTES = 12;
    Report written;
    Diagnostic noted = error_at(A_TREE_CODE, "x");
    for (std::size_t i = 0; i < NOTES; ++i) {
        noted.notes.push_back({.kind = "k", .location = {}, .detail = ""});
    }
    for (std::size_t i = 0; i < KEPT; ++i) {
        written.errors.push_back(noted);
    }
    written.error_count = KEPT;
    const std::string text = validation_report_lines(written);
    EXPECT_LE(static_cast<std::size_t>(std::ranges::count(text, '\n')),
              CHECK_OUTPUT_MAX_LINES);
    const ReportParse back = report(text);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.report.error_count, KEPT);
    EXPECT_EQ(back.report.errors.front().notes.size(), NOTES);
}

// --- The writer of a driver's check mode (check_mode_lines; 8a-4) ----------

// The place the check's diagnostics are given.
constexpr std::uint32_t CHECK_LINE = 4;
constexpr std::uint32_t CHECK_COLUMN = 7;
// A note's place in its template.
constexpr std::uint32_t NOTE_LINE = 6;
// The first character that is not a control character.
constexpr char32_t FIRST_PRINTABLE = 0x20;
// How much of a failing line a message shows.
constexpr std::size_t SHOWN_BYTES = 80;

Diagnostic check_error(std::string message, Severity severity = Severity::ERROR,
                       std::uint16_t code = A_PROTOCOL_CODE) {
    return Diagnostic{.severity = severity,
                      .code = code,
                      .location = {.file = "drivers/modbus/line1.yaml",
                                   .line = CHECK_LINE,
                                   .column = CHECK_COLUMN},
                      .message = std::move(message),
                      .notes = {}};
}

// Errors first, notes after their diagnostic, read back by the reader with
// the exit status the writer's count gives.
TEST(CheckModeLines, ErrorsBeforeWarningsAndReadBack) {
    Report written;
    Diagnostic error = check_error("no block plan");
    error.notes.push_back({.kind = "template",
                           .location = {.file = "templates/meter.yaml",
                                        .line = NOTE_LINE,
                                        .column = 3},
                           .detail = "point flow"});
    written.warnings.push_back(check_error("slow", Severity::WARNING));
    written.errors.push_back(error);
    written.error_count = 1;
    written.warning_count = 1;
    const CheckLines lines = check_mode_lines(written);
    EXPECT_EQ(lines.errors_written, 1U);
    EXPECT_EQ(lines.not_written, 0U);
    EXPECT_TRUE(lines.text.starts_with("CF-650\t")) << lines.text;
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    ASSERT_EQ(back.output.diagnostics.size(), 2U);
    EXPECT_EQ(format(back.output.diagnostics[0]), format(error));
    EXPECT_EQ(back.output.diagnostics[1].severity, Severity::WARNING);
}

// Every control character, DEL and C1 escaped, and read back as written.
TEST(CheckModeLines, ControlCharactersAreEscaped) {
    std::string message = "a";
    for (char32_t point = 0; point < FIRST_PRINTABLE; ++point) {
        message.push_back(static_cast<char>(point));
    }
    message += "\x7f\xc2\x80\xc2\x9f\\z";
    Report written;
    written.errors.push_back(check_error(message));
    written.error_count = 1;
    const CheckLines lines = check_mode_lines(written);
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.output.diagnostics.front().message, message);
    EXPECT_EQ(std::ranges::count(lines.text, '\n'), 1);
}

// A message too long for its line is cut after escaping, at an escape and
// UTF-8 boundary, with ` [cut]`, and the line is at most 4 KiB with its
// line feed (the review of 8a-4, Q4).
TEST(CheckModeLines, ALongMessageIsCutWithAMark) {
    std::string message;
    for (std::size_t i = 0; message.size() < 3 * CHECK_OUTPUT_MAX_LINE_BYTES;
         ++i) {
        // A tab, an e with an acute accent, a letter: an escape, a
        // two-byte sequence and a plain byte in turn.
        constexpr std::array<std::string_view, 3> PARTS{"\t", "\xc3\xa9", "x"};
        message += PARTS.at(i % PARTS.size());
    }
    Report written;
    written.errors.push_back(check_error(message));
    written.error_count = 1;
    const CheckLines lines = check_mode_lines(written);
    EXPECT_LE(lines.text.size(), CHECK_OUTPUT_MAX_LINE_BYTES);
    EXPECT_TRUE(lines.text.ends_with(" [cut]\n"))
        << lines.text.substr(0, SHOWN_BYTES);
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_TRUE(back.output.diagnostics.front().message.ends_with(" [cut]"));
}

// A line that fits exactly in 4 KiB is not cut; one byte more is.
TEST(CheckModeLines, ALineOfExactlyFourKibIsNotCut) {
    const std::string head = "CF-650\tdrivers/modbus/line1.yaml\t4\t7\t";
    const std::string exact(CHECK_OUTPUT_MAX_LINE_BYTES - head.size() - 1, 'm');
    Report written;
    written.errors.push_back(check_error(exact));
    written.error_count = 1;
    const CheckLines fits = check_mode_lines(written);
    EXPECT_EQ(fits.text.size(), CHECK_OUTPUT_MAX_LINE_BYTES);
    EXPECT_FALSE(fits.text.ends_with(" [cut]\n"));
    written.errors.front().message += 'm';
    const CheckLines cut = check_mode_lines(written);
    EXPECT_LE(cut.text.size(), CHECK_OUTPUT_MAX_LINE_BYTES);
    EXPECT_TRUE(cut.text.ends_with(" [cut]\n"));
    EXPECT_TRUE(parse(cut.text, 1).ok);
}

// Strictly below the reader's bounds, `more` counting what was not
// written, those only counted included; the reader takes it.
TEST(CheckModeLines, ALongOutputStaysBelowTheBoundsAndCountsTheRest) {
    constexpr std::size_t MANY = 2000;
    constexpr std::size_t COUNTED_ONLY = 5;
    Report written;
    const std::string message(CHECK_OUTPUT_MAX_LINE_BYTES, 'e');
    for (std::size_t i = 0; i < MANY; ++i) {
        written.errors.push_back(check_error(message));
    }
    written.warnings.push_back(check_error("w", Severity::WARNING));
    written.error_count = MANY + COUNTED_ONLY;
    written.warning_count = 1;
    const CheckLines lines = check_mode_lines(written);
    EXPECT_LT(lines.text.size(), CHECK_OUTPUT_MAX_BYTES);
    EXPECT_GT(lines.not_written, COUNTED_ONLY);
    EXPECT_EQ(lines.errors_written + lines.not_written,
              MANY + COUNTED_ONLY + 1);
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.output.not_written, lines.not_written);
}

TEST(CheckModeLines, ManyNotesStayBelowTheLines) {
    constexpr std::size_t KEPT = 1000;
    constexpr std::size_t NOTES = 9;
    Report written;
    Diagnostic noted = check_error("x");
    for (std::size_t i = 0; i < NOTES; ++i) {
        noted.notes.push_back({.kind = "k", .location = {}, .detail = ""});
    }
    for (std::size_t i = 0; i < KEPT; ++i) {
        written.errors.push_back(noted);
    }
    written.error_count = KEPT;
    const CheckLines lines = check_mode_lines(written);
    EXPECT_LT(static_cast<std::size_t>(std::ranges::count(lines.text, '\n')),
              CHECK_OUTPUT_MAX_LINES);
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.output.diagnostics.size() + back.output.not_written, KEPT);
}

// One error with `notes` notes of `detail`, then a second error.
Report one_noted_error(std::size_t notes, const std::string& detail,
                       bool second) {
    Report written;
    Diagnostic noted = check_error("first");
    noted.notes.assign(notes, {.kind = "k", .location = {}, .detail = detail});
    written.errors.push_back(noted);
    if (second) {
        written.errors.push_back(check_error("second"));
    }
    written.error_count = written.errors.size();
    return written;
}

// One error with more notes than the reader's lines: it is still
// written, with the notes that fit, so that exit 1 has its error line
// (13.1; the review of PR 260). The next error is counted in `more`.
TEST(CheckModeLines, TheFirstErrorIsWrittenWithTheNotesThatFitTheLines) {
    constexpr std::size_t NOTES = 20'000;
    const CheckLines lines =
        check_mode_lines(one_noted_error(NOTES, "d", true));
    EXPECT_EQ(lines.errors_written, 1U);
    EXPECT_EQ(lines.not_written, 1U);
    EXPECT_GT(lines.notes_left_out, 0U);
    EXPECT_LT(lines.notes_left_out, NOTES);
    EXPECT_LT(static_cast<std::size_t>(std::ranges::count(lines.text, '\n')),
              CHECK_OUTPUT_MAX_LINES);
}

// The reader takes it: the first error with the notes kept, and `more`.
TEST(CheckModeLines, TheFirstErrorCutInItsNotesIsReadBack) {
    constexpr std::size_t NOTES = 20'000;
    const CheckLines lines =
        check_mode_lines(one_noted_error(NOTES, "d", true));
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    ASSERT_EQ(back.output.diagnostics.size(), 1U);
    EXPECT_EQ(back.output.diagnostics.front().message, "first");
    EXPECT_EQ(back.output.diagnostics.front().notes.size(),
              NOTES - lines.notes_left_out);
    EXPECT_EQ(back.output.not_written, 1U);
}

// The same with notes too long for the reader's bytes.
TEST(CheckModeLines, TheFirstErrorIsWrittenWithTheNotesThatFitTheBytes) {
    constexpr std::size_t NOTES = 400;
    const CheckLines lines = check_mode_lines(one_noted_error(
        NOTES, std::string(CHECK_OUTPUT_MAX_LINE_BYTES, 'n'), false));
    EXPECT_EQ(lines.errors_written, 1U);
    EXPECT_EQ(lines.not_written, 0U);
    EXPECT_GT(lines.notes_left_out, 0U);
    EXPECT_LT(lines.text.size(), CHECK_OUTPUT_MAX_BYTES);
    const CheckParse back = parse(lines.text, 1);
    ASSERT_TRUE(back.ok) << back.reason;
    EXPECT_EQ(back.output.diagnostics.size(), 1U);
}

// A report of one error of `code`, and with `warning` one warning of it
// after an error of the protocol's own range.
Report with_code(std::uint16_t code, bool warning) {
    Report written;
    if (warning) {
        written.errors.push_back(check_error("e"));
        written.warnings.push_back(check_error("w", Severity::WARNING, code));
        written.warning_count = 1;
    } else {
        written.errors.push_back(check_error("e", Severity::ERROR, code));
    }
    written.error_count = 1;
    return written;
}

// True if `code` writes nothing and is named, as an error and as a warning.
::testing::AssertionResult refused_code(std::uint16_t code) {
    const CheckLines as_error = check_mode_lines(with_code(code, false));
    const CheckLines as_warning = check_mode_lines(with_code(code, true));
    if (as_error.code_out_of_range != code || !as_error.text.empty() ||
        as_error.errors_written != 0 || as_warning.code_out_of_range != code ||
        !as_warning.text.empty()) {
        return ::testing::AssertionFailure() << code << " was written";
    }
    return ::testing::AssertionSuccess();
}

// A code outside 641 to 699, an error's or a warning's, writes nothing and
// names the code: the check exits 2 (13.1; the review of PR 260). Code 0 is
// one of them, not "none" (its delta).
TEST(CheckModeLines, ACodeOutsideTheRangeWritesNothing) {
    EXPECT_TRUE(refused_code(0));
    EXPECT_TRUE(refused_code(113));
    EXPECT_TRUE(refused_code(640));
    EXPECT_TRUE(refused_code(700));
}

// Each end of the range is written and read back.
TEST(CheckModeLines, EachEndOfTheRangeIsWritten) {
    const CheckLines first = check_mode_lines(with_code(641, false));
    EXPECT_FALSE(first.code_out_of_range.has_value());
    EXPECT_TRUE(parse(first.text, 1).ok) << first.text;
    const CheckLines last = check_mode_lines(with_code(699, false));
    EXPECT_FALSE(last.code_out_of_range.has_value());
    EXPECT_TRUE(parse(last.text, 1).ok) << last.text;
}

// CW-606, CW-608 and CW-609 are written as warnings and read back; as
// errors, or a neighbour, they are a fault of the driver (CS 0.29; D-341,
// D-366).
TEST(CheckModeLines, CW606AndCW608AreWrittenAsWarnings) {
    for (const std::uint16_t code :
         {std::uint16_t{606}, std::uint16_t{608}, std::uint16_t{609}}) {
        Report written;
        written.warnings.push_back(check_error("w", Severity::WARNING, code));
        written.warning_count = 1;
        const CheckLines lines = check_mode_lines(written);
        EXPECT_FALSE(lines.code_out_of_range.has_value()) << code;
        EXPECT_TRUE(parse(lines.text, 0).ok) << lines.text;
    }
}

TEST(CheckModeLines, CW606AndCW608AsErrorsOrTheirNeighboursAreOutOfRange) {
    for (const std::uint16_t code :
         {std::uint16_t{606}, std::uint16_t{608}, std::uint16_t{609}}) {
        const CheckLines as_error = check_mode_lines(with_code(code, false));
        EXPECT_EQ(as_error.code_out_of_range, code);
        EXPECT_TRUE(as_error.text.empty());
    }
    EXPECT_TRUE(refused_code(605));
    EXPECT_TRUE(refused_code(607));
    EXPECT_TRUE(refused_code(610));
}

TEST(CheckModeLines, NothingToSayIsNoLine) {
    const CheckLines lines = check_mode_lines(Report{});
    EXPECT_EQ(lines.text, "");
    EXPECT_EQ(lines.errors_written, 0U);
    EXPECT_TRUE(parse(lines.text, 0).ok);
}

}  // namespace
}  // namespace scada::conf
