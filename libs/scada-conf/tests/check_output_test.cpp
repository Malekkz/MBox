// The reader of a check mode's standard output (configuration schemas 13.1):
// every rule at its edge, and the round trip with the writer.

#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"

#include <gtest/gtest.h>

#include <algorithm>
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

}  // namespace
}  // namespace scada::conf
