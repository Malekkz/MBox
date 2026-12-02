// Fuzz target of a driver's check mode (configuration schemas 13.1; slice
// 8a-4, D-211): what the check writes is always taken back whole by
// scada-conf's own strict reader, which is what stage 7 runs on it. The
// first byte chooses the mode:
// - even: the rest is an expanded file, loaded, compiled with the test
//   protocol (the compile of the start, `compile_file`) and written with
//   `check_mode_lines`; the check's exit status (1 with an error written, 0
//   with none) and the file's own files table are given to the reader;
// - odd: the rest is a report of diagnostics, records split at 0x00 and
//   notes at 0x01, each with an arbitrary message made valid UTF-8, its
//   severity from its first byte; the writer's lines go to the reader.
// Each diagnostic read back is the one written, or its cut form ending in
// ` [cut]`; with `more` they count every diagnostic. The seeds are pinned
// expanded files and reports with control characters and a line cut at
// exactly 4 KiB (the review of 8a-4).

#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/load.h"
#include "scada/driver/zone_table.h"
#include "test_protocol.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace conf = scada::conf;
namespace driver = scada::driver;

// No zone: a device with a local time is refused, as in a tree whose zone
// the unit lacks; nothing is read from disk.
class NoZones final : public driver::ZoneSource {
public:
    [[nodiscard]] scada::Result<driver::ZoneTable> zone(
        std::string_view /*name*/) const noexcept override {
        return scada::Status(scada::StatusCode::NOT_FOUND, "no zone");
    }
};

bool any_process(std::string_view /*process*/) noexcept {
    return true;
}

// The UTF-8 lead and continuation bytes (RFC 3629, section 4).
constexpr unsigned char CONTINUATION = 0x80;
constexpr unsigned char CONTINUATION_MASK = 0xC0;
constexpr unsigned char FIRST_LEAD_OF_TWO = 0xC2;
constexpr unsigned char LAST_LEAD_OF_TWO = 0xDF;
constexpr unsigned char FIRST_LEAD_OF_THREE = 0xE0;
constexpr unsigned char SURROGATE_LEAD = 0xED;
constexpr unsigned char FIRST_LEAD_OF_FOUR = 0xF0;
constexpr unsigned char LAST_LEAD_OF_FOUR = 0xF4;
// The second byte below which a three-byte form after 0xE0 is overlong,
// and at or above which one after 0xED is a surrogate.
constexpr unsigned char THREE_BYTE_EDGE = 0xA0;
// The same edge for four bytes: overlong after 0xF0, past U+10FFFF after
// 0xF4.
constexpr unsigned char FOUR_BYTE_EDGE = 0x90;

// The length of the sequence `byte` leads, or 0 if it cannot lead one.
std::size_t lead_length(unsigned char byte) {
    if (byte < CONTINUATION) {
        return 1;
    }
    if (byte >= FIRST_LEAD_OF_TWO && byte <= LAST_LEAD_OF_TWO) {
        return 2;
    }
    if (byte >= FIRST_LEAD_OF_THREE && byte < FIRST_LEAD_OF_FOUR) {
        return 3;
    }
    if (byte >= FIRST_LEAD_OF_FOUR && byte <= LAST_LEAD_OF_FOUR) {
        return 4;
    }
    return 0;
}

// Whether the `length` bytes of `text` at `index` are one whole sequence
// the reader takes: overlong, surrogate and past-U+10FFFF forms are
// refused by it, so kept to plain cases here.
bool whole_sequence(std::string_view text, std::size_t index,
                    std::size_t length) {
    if (index + length > text.size()) {
        return false;
    }
    for (std::size_t more = 1; more < length; ++more) {
        const auto next = static_cast<unsigned char>(text[index + more]);
        if ((next & CONTINUATION_MASK) != CONTINUATION) {
            return false;
        }
    }
    const auto byte = static_cast<unsigned char>(text[index]);
    const auto second =
        length > 1 ? static_cast<unsigned char>(text[index + 1]) : 0;
    if (length == 3) {
        return (byte != FIRST_LEAD_OF_THREE || second >= THREE_BYTE_EDGE) &&
               (byte != SURROGATE_LEAD || second < THREE_BYTE_EDGE);
    }
    if (length == 4) {
        return (byte != FIRST_LEAD_OF_FOUR || second >= FOUR_BYTE_EDGE) &&
               (byte != LAST_LEAD_OF_FOUR || second < FOUR_BYTE_EDGE);
    }
    return true;
}

// `text` with every byte that is not part of valid UTF-8 replaced by `?`.
std::string valid_utf8(std::string_view text) {
    std::string out;
    std::size_t index = 0;
    while (index < text.size()) {
        const std::size_t length =
            lead_length(static_cast<unsigned char>(text[index]));
        if (length == 0 || !whole_sequence(text, index, length)) {
            out.push_back('?');
            ++index;
            continue;
        }
        out.append(text.substr(index, length));
        index += length;
    }
    return out;
}

// The codes the odd mode gives its diagnostics: CF-641 and the 58 after
// it, a spread of codes for the writer and the reader to carry.
constexpr unsigned FIRST_CODE = 641;
constexpr unsigned CODE_SPREAD = 59;

const std::vector<std::string>& report_files() {
    static const std::vector<std::string> NAMES{"drivers/modbus/line1.yaml",
                                                "templates/meter.yaml"};
    return NAMES;
}

// The report the odd mode reads from `text`.
conf::Report report_of(std::string_view text) {
    conf::Report report;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find('\0', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string_view record = text.substr(start, end - start);
        conf::Diagnostic diagnostic;
        diagnostic.severity = !record.empty() && (record.front() & 1) != 0
                                  ? conf::Severity::WARNING
                                  : conf::Severity::ERROR;
        diagnostic.code = static_cast<std::uint16_t>(
            FIRST_CODE +
            (record.empty()
                 ? 0
                 : static_cast<unsigned char>(record.front()) % CODE_SPREAD));
        diagnostic.location = {
            .file = report_files()[record.size() % 2],
            .line = 1 + static_cast<std::uint32_t>(record.size()),
            .column = 1};
        const std::size_t note = record.find('\1');
        diagnostic.message = valid_utf8(record.substr(0, note));
        if (diagnostic.message.empty()) {
            diagnostic.message = "m";
        }
        if (note != std::string_view::npos) {
            diagnostic.notes.push_back(
                {.kind = "template",
                 .location = {.file = report_files()[1],
                              .line = 2,
                              .column = 3},
                 .detail = valid_utf8(record.substr(note + 1))});
        }
        (diagnostic.severity == conf::Severity::ERROR ? report.errors
                                                      : report.warnings)
            .push_back(std::move(diagnostic));
        start = end + 1;
    }
    report.error_count = report.errors.size();
    report.warning_count = report.warnings.size();
    return report;
}

// The diagnostic read back is the one written, or its cut form.
bool same_or_cut(const conf::Diagnostic& written,
                 const conf::Diagnostic& read) {
    const auto fits = [](const std::string& original, const std::string& back) {
        constexpr std::string_view MARK = " [cut]";
        return back == original ||
               (back.ends_with(MARK) && original.starts_with(back.substr(
                                            0, back.size() - MARK.size())));
    };
    if (written.code != read.code || written.severity != read.severity ||
        !(written.location == read.location) ||
        written.notes.size() != read.notes.size() ||
        !fits(written.message, read.message)) {
        return false;
    }
    for (std::size_t i = 0; i < written.notes.size(); ++i) {
        if (written.notes[i].kind != read.notes[i].kind ||
            !fits(written.notes[i].detail, read.notes[i].detail)) {
            return false;
        }
    }
    return true;
}

// The writer's lines of `report` are read back whole, the same.
void round_trip(const conf::Report& report, bool refused,
                const std::vector<std::string>& files) {
    const conf::CheckLines lines = conf::check_mode_lines(report);
    if (refused && lines.errors_written == 0) {
        return;  // exit 2: the caller does not read the output
    }
    if (lines.text.size() >= conf::CHECK_OUTPUT_MAX_BYTES) {
        scada::panic("the check's output reached the reader's bound");
    }
    const conf::CheckParse back =
        conf::parse_check_output(lines.text, refused ? 1 : 0, files);
    if (!back.ok) {
        scada::panic("the reader refused what the check wrote");
    }
    std::vector<const conf::Diagnostic*> written;
    written.reserve(report.errors.size() + report.warnings.size());
    for (const conf::Diagnostic& error : report.errors) {
        written.push_back(&error);
    }
    for (const conf::Diagnostic& warning : report.warnings) {
        written.push_back(&warning);
    }
    if (back.output.diagnostics.size() > written.size() ||
        back.output.diagnostics.size() + back.output.not_written !=
            report.error_count + report.warning_count) {
        scada::panic("the check's diagnostics do not add up");
    }
    for (std::size_t i = 0; i < back.output.diagnostics.size(); ++i) {
        if (!same_or_cut(*written[i], back.output.diagnostics[i])) {
            scada::panic("a diagnostic changed on its way to the reader");
        }
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    if (bytes.empty()) {
        return 0;
    }
    std::string text;
    text.reserve(bytes.size() - 1);
    for (const std::uint8_t byte : bytes.subspan(1)) {
        text.push_back(static_cast<char>(byte));
    }
    if ((bytes.front() & 1U) != 0) {
        round_trip(report_of(text), true, report_files());
        return 0;
    }
    scada::Result<conf::ExpandedConfig> file =
        conf::load_expanded_config(text, &any_process);
    if (!file.ok()) {
        return 0;
    }
    const std::span<const std::string> names =
        file.value().tree.document.files();
    const std::vector<std::string> files(names.begin(), names.end());
    const driver::test::TestProtocol protocol;
    const NoZones zones;
    const driver::FileCompile compiled = driver::compile_file(
        std::make_unique<conf::ExpandedConfig>(std::move(file.value())),
        protocol, zones);
    if (compiled.status.code() == scada::StatusCode::RESOURCE_EXHAUSTED) {
        return 0;
    }
    const bool refused =
        !compiled.status.ok() || compiled.report.error_count > 0;
    round_trip(compiled.report, refused, files);
    return 0;
}
