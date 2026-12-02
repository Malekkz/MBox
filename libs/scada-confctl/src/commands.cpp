#include "scada/confctl/commands.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/context.h"
#include "scada/confctl/flows.h"
#include "scada/confctl/interrupt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <fcntl.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

namespace {

std::string_view command_name(ConfigCommand command) noexcept {
    switch (command) {
        case ConfigCommand::STAGE:
            return "scadactl config stage";
        case ConfigCommand::VALIDATE:
            return "scadactl config validate";
    }
    return "scadactl config";
}

// The first byte JSON does not escape (RFC 8259, 7).
constexpr unsigned FIRST_PRINTABLE = 0x20U;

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

int write(std::ostream& out, std::ostream& err, const std::string& text,
          int code) {
    out << text << std::flush;
    if (!out) {
        err << "scadactl: writing the output failed\n";
        return EXIT_FAILED;
    }
    return code;
}

int print_stage(const ConfigRequest& request, const StageOutcome& outcome,
                std::ostream& out, std::ostream& err) {
    const int code = outcome.staged ? EXIT_OK : EXIT_FAILED;
    if (request.json) {
        return write(out, err,
                     report_json("stage", outcome.staged, outcome.report, {}),
                     code);
    }
    std::string text = report_lines(outcome.report);
    if (outcome.staged) {
        text += "staged " + std::to_string(outcome.files) + " files (" +
                std::to_string(outcome.bytes) + " bytes)\n";
    } else {
        text += "not staged: " + std::to_string(outcome.report.error_count) +
                " errors; staging/ is unchanged\n";
    }
    return write(out, err, text, code);
}

int print_validate(const ConfigRequest& request, const ValidateOutcome& outcome,
                   std::ostream& out, std::ostream& err) {
    const int code = outcome.accepted ? EXIT_OK : EXIT_FAILED;
    if (!outcome.child_errors.empty()) {
        err << "scadactl: the validation child wrote:\n"
            << outcome.child_errors << "\n";
    }
    if (!outcome.check_errors.empty()) {
        err << "scadactl: the last check wrote:\n"
            << outcome.check_errors << "\n";
    }
    if (request.json) {
        return write(out, err,
                     report_json("validate", outcome.accepted, outcome.report,
                                 outcome.config_id),
                     code);
    }
    std::string text = report_lines(outcome.report);
    text +=
        outcome.accepted
            ? "accepted: config_id " + outcome.config_id + ", " +
                  std::to_string(outcome.report.warning_count) + " warnings\n"
            : "refused: " + std::to_string(outcome.report.error_count) +
                  " errors, " + std::to_string(outcome.report.warning_count) +
                  " warnings\n";
    return write(out, err, text, code);
}

// The store lock, or a message naming its holder past the wait.
Result<confstore::StoreLock> lock_store(const Context& context,
                                        const confstore::Store& store,
                                        ConfigCommand command,
                                        std::ostream& err) {
    Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store, command_name(command), context.store_lock_wait);
    if (!lock.ok() && lock.status().code() == StatusCode::TIMEOUT) {
        const Result<confstore::LockHolder> holder =
            confstore::read_lock_holder(store);
        err << "scadactl: the configuration store is in use";
        if (holder.ok()) {
            err << " by " << holder.value().command << " (pid "
                << holder.value().pid << ")";
        }
        err << "\n";
    }
    return lock;
}

std::string_view short_name(ConfigCommand command) noexcept {
    return command == ConfigCommand::STAGE ? "stage" : "validate";
}

// A command that failed, not a tree that was refused: the message on `err`,
// and with --json a document that says so on `out` (exit 1 either way).
int fail(const ConfigRequest& request, std::ostream& out, std::ostream& err,
         std::string_view message, int code = EXIT_FAILED) {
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
         const Status& status, int code = EXIT_FAILED) {
    return fail(request, out, err, status.message(), code);
}

Fd open_source(const std::string& path) {
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return Fd(::open(path.c_str(), FLAGS));
}

// An apply an earlier command left `started` (13.4): observed again from
// now for 30 s and recorded before this command's own work; the operator
// is told, since it delays the command.
constexpr Status INTERRUPTED{
    StatusCode::FAILED_PRECONDITION,
    "interrupted: the apply was recorded incomplete and the locks released"};

// What the operator is told of an apply recorded `incomplete` (the review of
// slice 102d, Q1): the commit stands, the running services do not apply it.
std::string incomplete_text(confstore::VersionNumber version) {
    return "active as version " + std::to_string(version) +
           "; the running services do not apply it now; it takes effect when "
           "scada-tagd next starts";
}

// What the operator is told of an observed apply's result.
void tell_result(const confcommit::ObservedApply& observed, std::ostream& err) {
    if (observed.result == confstore::ApplyState::INCOMPLETE) {
        err << "scadactl: " << incomplete_text(observed.version) << "\n";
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

// An apply an earlier command left `started` (13.4): observed again from
// now for 30 s and recorded before this command's own work; the operator
// is told, since it delays the command. A Ctrl-C or SIGTERM meanwhile
// records `incomplete` at once, and the command stops.
Status finish_earlier(const Context& context, const confstore::Store& store,
                      const confstore::StoreLock& lock, std::ostream& err) {
    if (context.reports == nullptr || context.observer_clock == nullptr) {
        return {StatusCode::INVALID_ARGUMENT,
                "no source of the apply's reports was given"};
    }
    const InterruptGuard interrupt;
    confcommit::ObserveSetup setup;
    setup.refused = context.refused;
    setup.stop = &InterruptGuard::flag();
    const Result<std::optional<confcommit::ObservedApply>> finished =
        confcommit::finish_earlier_apply(store, lock, *context.reports,
                                         *context.observer_clock, setup,
                                         context.owner, *context.ops);
    if (!finished.ok()) {
        return finished.status();
    }
    const std::optional<confcommit::ObservedApply>& observed = finished.value();
    if (!observed.has_value()) {
        return {};
    }
    err << "scadactl: the apply of version " << observed->version
        << ", which an earlier command left unfinished, was observed again: "
        << confstore::to_text(observed->result) << "\n";
    tell_result(*observed, err);
    return observed->stopped ? INTERRUPTED : Status();
}

}  // namespace

int run_config(const ConfigRequest& request, const Context& context,
               std::ostream& out, std::ostream& err) {
    // C-1 first: nothing is opened for a caller that is not root.
    if (const Status status = require_root(context.credentials); !status.ok()) {
        return fail(request, out, err, status, EXIT_REFUSED);
    }
    Fd source;
    if (request.command == ConfigCommand::STAGE) {
        source = open_source(request.source);
        if (!source.valid()) {
            return fail(request, out, err,
                        request.source +
                            " cannot be opened as a directory (a link is "
                            "not followed)");
        }
    }
    const Result<confstore::Store> store =
        confstore::Store::open(context.store_root.string());
    if (!store.ok()) {
        return fail(request, out, err, store.status());
    }
    const Result<confstore::StoreLock> lock =
        lock_store(context, store.value(), request.command, err);
    if (!lock.ok()) {
        return lock.status().code() == StatusCode::TIMEOUT
                   ? fail(request, out, err,
                          "the configuration store is in use")
                   : fail(request, out, err, lock.status());
    }
    // What an earlier command or a power cut left is finished first (13.4).
    const Result<confcommit::RecoveryReport> recovered = confcommit::recover(
        store.value(), lock.value(), context.now_ms(), context.owner,
        /*after_boot=*/false, *context.ops);
    if (!recovered.ok()) {
        return fail(request, out, err, recovered.status());
    }
    for (const confstore::VersionNumber version :
         recovered.value().not_applied) {
        err << "scadactl: recovery recorded version " << version
            << " as not applied: an earlier command or a power cut stopped "
               "its commit\n";
    }
    if (const Status status =
            finish_earlier(context, store.value(), lock.value(), err);
        !status.ok()) {
        return fail(request, out, err, status);
    }
    switch (request.command) {
        case ConfigCommand::STAGE: {
            const Result<StageOutcome> staged =
                stage_tree(context, store.value(), lock.value(), source.get());
            if (!staged.ok()) {
                return fail(request, out, err, staged.status());
            }
            return print_stage(request, staged.value(), out, err);
        }
        case ConfigCommand::VALIDATE: {
            const Result<ValidateOutcome> validated =
                validate_staged(context, store.value(), lock.value());
            if (!validated.ok()) {
                return fail(request, out, err, validated.status());
            }
            return print_validate(request, validated.value(), out, err);
        }
    }
    return EXIT_FAILED;
}

int run_config_on_unit(const ConfigRequest& request, std::ostream& out,
                       std::ostream& err) {
    // C-1 on the process's own credentials before anything else is read.
    if (const Status status = require_root(process_credentials());
        !status.ok()) {
        return fail(request, out, err, status, EXIT_REFUSED);
    }
    UnitContext unit;
    if (const Status status = unit.load(); !status.ok()) {
        return fail(request, out, err, status);
    }
    return run_config(request, unit.context(), out, err);
}

LockTimes lock_times() {
    LockTimes times;
    times.store_lock_wait = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            confstore::DEFAULT_LOCK_WAIT)
            .count());
    times.validation_child_wall = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            conf::validation_child_limits().wall)
            .count());
    std::uint64_t checked = 0;
    for (const std::string& process : conf::unit_processes()) {
        if (process == "io" || process.starts_with("drv-")) {
            ++checked;
        }
    }
    times.checks = checked * conf::check_limits().wall_seconds;
    times.earlier_observation = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            confcommit::OBSERVE_WINDOW)
            .count());
    times.validate_host_hold = times.validation_child_wall + times.checks;
    times.validate_hold = times.earlier_observation + times.validate_host_hold;
    return times;
}

std::string config_help() {
    const LockTimes times = lock_times();
    const auto seconds = [](std::uint64_t value) {
        return std::to_string(value) + " s";
    };
    return "Configuration commands (root only):\n"
           "  config stage <dir>   Copies the tree below <dir> into the\n"
           "                       store's staging/, replacing what was\n"
           "                       staged. Nothing is copied if any entry is\n"
           "                       refused: a symbolic link, a file with\n"
           "                       more than one link, anything that is not\n"
           "                       a regular file or a directory, or a tree\n"
           "                       over its limits.\n"
           "  config validate      Validates staging/ in the validation\n"
           "                       child and runs each protocol's check on\n"
           "                       the result. Writes nothing in the store\n"
           "                       but each check's file in check/, removed\n"
           "                       when the check ends.\n"
           "\n"
           "The config commands run only as root, never set-user-id, and\n"
           "take nothing from the environment: the author of a change is the\n"
           "real uid, so under sudo it is root. One config command runs at a\n"
           "time. Each first finishes an apply that an earlier command left\n"
           "unfinished, observing it again for up to " +
           seconds(times.earlier_observation) +
           ". validate then holds\n"
           "the host lock of the checks for up to " +
           seconds(times.validation_child_wall) +
           " (the validation child's\n"
           "wall-clock limit) and " +
           seconds(times.checks) + " (each protocol's check), " +
           seconds(times.validate_host_hold) +
           " in all, before a\n"
           "hostile tree is refused; it holds the store lock for up to " +
           seconds(times.validate_hold) +
           ".\n"
           "Another config command waits at most " +
           seconds(times.store_lock_wait) +
           " for the store lock,\n"
           "then fails, naming the command that holds it.\n"
           "A full disk refuses a stage: nothing is changed then.\n"
           "Exit status: 0 done, 1 the tree was refused or the command\n"
           "failed, 2 refused before any work (not root).\n";
}

}  // namespace scada::confctl
