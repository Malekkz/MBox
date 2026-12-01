// Fuzz target of the reader of a check mode's standard output (configuration
// schemas 13.1): any input is read as a whole or refused as a whole, within
// the limits, and never throws. Output it accepts is written again by
// `check_output_lines` and read back to the same diagnostics. The first byte
// chooses the exit status (its lowest bit); the rest is the output. The seeds
// are outputs of every form, and refused ones.

#include "scada/common/panic.h"
#include "scada/conf/check_output.h"
#include "scada/conf/diagnostic.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

// The names of the expanded file's `files` table.
const std::vector<std::string>& files() {
    static const std::vector<std::string> NAMES{
        "drivers/modbus/line1.yaml", "templates/meter.yaml", "areas.yaml"};
    return NAMES;
}

bool same(const scada::conf::Diagnostic& lhs,
          const scada::conf::Diagnostic& rhs) {
    if (lhs.severity != rhs.severity || lhs.code != rhs.code ||
        !(lhs.location == rhs.location) || lhs.message != rhs.message ||
        lhs.notes.size() != rhs.notes.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.notes.size(); ++i) {
        const auto& left = lhs.notes[i];
        const auto& right = rhs.notes[i];
        if (left.kind != right.kind || !(left.location == right.location) ||
            left.detail != right.detail) {
            return false;
        }
    }
    return true;
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    if (bytes.empty()) {
        return 0;
    }
    const int exit_status = (bytes.front() & 1U) != 0 ? 1 : 0;
    std::string text;
    text.reserve(bytes.size() - 1);
    for (const std::uint8_t byte : bytes.subspan(1)) {
        text.push_back(static_cast<char>(byte));
    }
    const scada::conf::CheckParse parse =
        scada::conf::parse_check_output(text, exit_status, files());
    if (!parse.ok) {
        if (parse.reason.empty()) {
            scada::panic("a refusal without a reason");
        }
        return 0;
    }
    std::string again;
    for (const scada::conf::Diagnostic& diagnostic : parse.output.diagnostics) {
        again += scada::conf::check_output_lines(diagnostic);
    }
    if (parse.output.not_written != 0) {
        again += "more\t" + std::to_string(parse.output.not_written) + "\n";
    }
    // The writer's form may be longer than the input (it escapes what the
    // input may have written raw only where allowed), so its bounds are
    // not checked here; what matters is that it reads back the same.
    const scada::conf::CheckParse back =
        scada::conf::parse_check_output(again, exit_status, files());
    if (!back.ok) {
        scada::panic("the reader refused what the writer wrote");
    }
    if (back.output.not_written != parse.output.not_written ||
        back.output.diagnostics.size() != parse.output.diagnostics.size()) {
        scada::panic("the output changed in a round trip");
    }
    for (std::size_t i = 0; i < back.output.diagnostics.size(); ++i) {
        if (!same(back.output.diagnostics[i], parse.output.diagnostics[i])) {
            scada::panic("a diagnostic changed in a round trip");
        }
    }
    return 0;
}
