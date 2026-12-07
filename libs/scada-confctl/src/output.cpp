#include "output.h"

#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/confcommit/observe.h"
#include "scada/confctl/commands.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"

#include <cstddef>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl::detail {

namespace {

// The first byte JSON does not escape (RFC 8259, 7).
constexpr unsigned FIRST_PRINTABLE = 0x20U;

void append_diagnostics(std::string& out,
                        const std::vector<conf::Diagnostic>& list) {
    out.push_back('[');
    bool first = true;
    for (const conf::Diagnostic& diagnostic : list) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        append_json_string(out, conf::format(diagnostic));
    }
    out.push_back(']');
}

}  // namespace

std::string_view command_name(ConfigCommand command) noexcept {
    switch (command) {
        case ConfigCommand::STAGE:
            return "scadactl config stage";
        case ConfigCommand::VALIDATE:
            return "scadactl config validate";
        case ConfigCommand::COMMIT:
            return "scadactl config commit";
        case ConfigCommand::ROLLBACK:
            return "scadactl config rollback";
        case ConfigCommand::HISTORY:
            return "scadactl config history";
    }
    return "scadactl config";
}

void append_json_string(std::string& out, std::string_view text) {
    out.push_back('"');
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '"' || character == '\\') {
            out.push_back('\\');
            out.push_back(character);
        } else if (byte < FIRST_PRINTABLE) {
            constexpr std::string_view HEX = "0123456789abcdef";
            constexpr unsigned NIBBLE = 4;
            constexpr unsigned LOW = 0x0FU;
            out.append("\\u00");
            out.push_back(HEX[byte >> NIBBLE]);
            out.push_back(HEX[byte & LOW]);
        } else {
            out.push_back(character);
        }
    }
    out.push_back('"');
}

// The report as 1.4 lists it: errors, then warnings, then how many were
// found past the ones listed.
std::string report_lines(const conf::Report& report) {
    std::string out;
    for (const conf::Diagnostic& diagnostic : report.errors) {
        out += conf::format(diagnostic) + "\n";
    }
    for (const conf::Diagnostic& diagnostic : report.warnings) {
        out += conf::format(diagnostic) + "\n";
    }
    const std::size_t more_errors = report.error_count - report.errors.size();
    const std::size_t more_warnings =
        report.warning_count - report.warnings.size();
    if (more_errors != 0 || more_warnings != 0) {
        out += "... and " + std::to_string(more_errors) + " errors and " +
               std::to_string(more_warnings) + " warnings more\n";
    }
    return out;
}

std::string report_json(std::string_view command, bool accepted,
                        const conf::Report& report,
                        const std::string& config_id) {
    std::string out = "{\"command\":";
    append_json_string(out, command);
    out += ",\"outcome\":";
    out += accepted ? "\"accepted\"" : "\"refused\"";
    out += ",\"accepted\":";
    out += accepted ? "true" : "false";
    if (!config_id.empty()) {
        out += ",\"config_id\":";
        append_json_string(out, config_id);
    }
    out += ",\"error_count\":" + std::to_string(report.error_count);
    out += ",\"warning_count\":" + std::to_string(report.warning_count);
    out += ",\"errors\":";
    append_diagnostics(out, report.errors);
    out += ",\"warnings\":";
    append_diagnostics(out, report.warnings);
    out += "}\n";
    return out;
}

int write_text(std::ostream& out, std::ostream& err, const std::string& text,
               int code) {
    out << text << std::flush;
    if (!out) {
        err << "scadactl: writing the output failed\n";
        return EXIT_FAILED;
    }
    return code;
}

std::string_view short_name(ConfigCommand command) noexcept {
    switch (command) {
        case ConfigCommand::STAGE:
            return "stage";
        case ConfigCommand::VALIDATE:
            return "validate";
        case ConfigCommand::COMMIT:
            return "commit";
        case ConfigCommand::ROLLBACK:
            return "rollback";
        case ConfigCommand::HISTORY:
            return "history";
    }
    return "config";
}

// A command that failed, not a tree that was refused: the message on `err`,
// and with --json a document that says so on `out` (exit 1 either way).
int fail(const ConfigRequest& request, std::ostream& out, std::ostream& err,
         std::string_view message, int code) {
    err << "scadactl: " << message << "\n";
    if (request.json) {
        std::string text = R"({"command":)";
        append_json_string(text, short_name(request.command));
        text += R"(,"outcome":"failed","error":)";
        append_json_string(text, message);
        text += "}\n";
        out << text << std::flush;
    }
    return code;
}

int fail(const ConfigRequest& request, std::ostream& out, std::ostream& err,
         const Status& status, int code) {
    return fail(request, out, err, status.message(), code);
}

// What the operator is told of an apply recorded `incomplete` (the review of
// slice 102d, Q1): the commit stands, and not every running service applied
// it. A new tag set waits for scada-tagd's next start, since scada-tagd does
// not yet change the generation while it runs (102g-2); a reload is applied
// by each service as it sees `active` (D-227).
std::string incomplete_text(confstore::VersionNumber version,
                            confstore::ApplyKind kind) {
    if (kind == confstore::ApplyKind::RELOAD) {
        return "active as version " + std::to_string(version) +
               "; not every running service reported it applied within 30 s";
    }
    return "active as version " + std::to_string(version) +
           "; the running services do not apply it now; it takes effect when "
           "scada-tagd next starts";
}

// What the operator is told of an observed apply's result.
void tell_result(const confcommit::ObservedApply& observed, std::ostream& err) {
    if (observed.result == confstore::ApplyState::INCOMPLETE) {
        err << "scadactl: " << incomplete_text(observed.version, observed.kind)
            << "\n";
    }
    if (observed.switched_back_to.has_value()) {
        err << "scadactl: active went back to version "
            << *observed.switched_back_to
            << ": scada-tagd refused the new tag set\n";
    } else if (observed.result == confstore::ApplyState::FAILED &&
               observed.kind == confstore::ApplyKind::RESTART &&
               !observed.previous.has_value()) {
        err << "scadactl: version " << observed.version
            << " is the first version and scada-tagd refused its tag set: "
               "there is no data plane until a fixed tree is committed\n";
    }
}

}  // namespace scada::confctl::detail
