#ifndef SCADA_CONFCTL_OUTPUT_H
#define SCADA_CONFCTL_OUTPUT_H

// What the config commands print (configuration schemas 1.4, 13): their
// reports as lines or one JSON document, their failures, and what the
// operator is told of an apply. Shared by commands.cpp and commit.cpp.

#include "scada/conf/diagnostic.h"
#include "scada/confcommit/observe.h"
#include "scada/confctl/commands.h"
#include "scada/confstore/layout.h"

#include <iosfwd>
#include <string>
#include <string_view>

namespace scada::confctl::detail {

// The command as the store lock's holder names it.
[[nodiscard]] std::string_view command_name(ConfigCommand command) noexcept;
// The command's word in a JSON document.
[[nodiscard]] std::string_view short_name(ConfigCommand command) noexcept;

// `text` as a JSON string, appended to `out`.
void append_json_string(std::string& out, std::string_view text);

// The report as 1.4 lists it: errors, then warnings, then how many were
// found past the ones listed.
[[nodiscard]] std::string report_lines(const conf::Report& report);
// The report as one JSON document.
[[nodiscard]] std::string report_json(std::string_view command, bool accepted,
                                      const conf::Report& report,
                                      const std::string& config_id);

// Writes `text` to `out`: `code`, or EXIT_FAILED with a message on `err`
// if it cannot be written.
[[nodiscard]] int write_text(std::ostream& out, std::ostream& err,
                             const std::string& text, int code);

// A command that failed, not a tree that was refused: the message on
// `err`, and with --json a document that says so on `out`; returns `code`.
[[nodiscard]] int fail(const ConfigRequest& request, std::ostream& out,
                       std::ostream& err, std::string_view message,
                       int code = EXIT_FAILED);
[[nodiscard]] int fail(const ConfigRequest& request, std::ostream& out,
                       std::ostream& err, const Status& status,
                       int code = EXIT_FAILED);

// What the operator is told of an apply recorded `incomplete` (the review
// of slice 102d, Q1): the commit stands, and not every running service
// reported it applied within 30 s.
[[nodiscard]] std::string incomplete_text(confstore::VersionNumber version);

// What the operator is told of an observed apply's result.
void tell_result(const confcommit::ObservedApply& observed, std::ostream& err);

}  // namespace scada::confctl::detail

#endif  // SCADA_CONFCTL_OUTPUT_H
