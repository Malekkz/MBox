#include "scada/confctl/commands.h"
#include "scada/confctl/commit.h"

#include "commit.h"
#include "diff.h"
#include "output.h"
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
#include "scada/confctl/history.h"
#include "scada/confctl/interrupt.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <fcntl.h>

#include <chrono>
#include <cstdint>
#include <new>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

namespace {

using detail::command_name;
using detail::fail;
using detail::report_json;
using detail::report_lines;
using detail::tell_result;
using detail::write_text;

int print_stage(const ConfigRequest& request, const StageOutcome& outcome,
                std::ostream& out, std::ostream& err) {
    const int code = outcome.staged ? EXIT_OK : EXIT_FAILED;
    if (request.json) {
        return write_text(
            out, err, report_json("stage", outcome.staged, outcome.report, {}),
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
    return write_text(out, err, text, code);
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
        return write_text(out, err,
                          report_json("validate", outcome.accepted,
                                      outcome.report, outcome.config_id),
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
    return write_text(out, err, text, code);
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

// What refuses a commit before any work (exit 2; the review of slice 102d,
// Q3): --json without --confirm; no way to confirm or to give the comment;
// an empty comment. Empty for anything else.
std::string_view refused_commit(const ConfigRequest& request,
                                const Context& context) {
    const bool rollback = request.command == ConfigCommand::ROLLBACK;
    if (request.command != ConfigCommand::COMMIT && !rollback) {
        return {};
    }
    if (request.json && !request.confirm) {
        return rollback ? "rollback --json needs --confirm and --comment"
                        : "commit --json needs --confirm";
    }
    if (request.comment.has_value() && is_blank_comment(*request.comment)) {
        return "a commit needs a comment";
    }
    const bool terminal =
        context.prompter != nullptr && context.prompter->interactive();
    if (!request.confirm && !terminal) {
        return rollback ? "rollback asks for confirmation on a terminal: run "
                          "it on one, or give --confirm"
                        : "commit asks for confirmation on a terminal: run "
                          "it on one, or give --confirm";
    }
    // A rollback takes its comment as a commit does (D-225).
    if (!request.comment.has_value() && (request.json || !terminal)) {
        return rollback ? "a rollback needs a comment: give --comment"
                        : "a commit needs a comment: give --comment";
    }
    return {};
}

// `config history` (13.2; D-225): both history files read under the store
// lock, which is released before anything is formatted, so a reader never
// holds a writer up longer than the read. It repairs and writes nothing.
int run_history(const ConfigRequest& request, const Context& context,
                const confstore::Store& store, std::ostream& out,
                std::ostream& err) {
    Result<std::vector<confstore::HistoryEntry>> entries =
        std::vector<confstore::HistoryEntry>{};
    {
        const Result<confstore::StoreLock> lock =
            lock_store(context, store, request.command, err);
        if (!lock.ok()) {
            return lock.status().code() == StatusCode::TIMEOUT
                       ? fail(request, out, err,
                              "the configuration store is in use")
                       : fail(request, out, err, lock.status());
        }
        entries = confcommit::read_history_entries(store);
    }
    if (!entries.ok()) {
        return fail(request, out, err, entries.status());
    }
    const std::string text = request.json
                                 ? history_json(entries.value(), request.limit)
                                 : history_text(entries.value(), request.limit);
    return write_text(out, err, text, EXIT_OK);
}

}  // namespace

namespace detail {

// `config diff` (D-299): both trees read and compared under the store
// lock, as `history` reads, into a bounded result printed once the lock is
// released, so a slow terminal never holds a writer up. It runs no
// recovery and writes nothing.
int run_diff(const ConfigRequest& request, const Context& context,
             const confstore::Store& store, std::ostream& out,
             std::ostream& err) {
    try {
        Comparison comparison;
        {
            const Result<confstore::StoreLock> lock =
                lock_store(context, store, request.command, err);
            if (!lock.ok()) {
                return lock.status().code() == StatusCode::TIMEOUT
                           ? fail(request, out, err,
                                  "the configuration store is in use")
                           : fail(request, out, err, lock.status());
            }
            comparison = compare_trees(request, context, store);
        }
        if (!comparison.refused.empty()) {
            return fail(request, out, err, comparison.refused, EXIT_REFUSED);
        }
        if (!comparison.failed.empty()) {
            return fail(request, out, err, comparison.failed);
        }
        return write_text(
            out, err,
            request.json ? diff_json(comparison) : diff_text(comparison),
            EXIT_OK);
    } catch (const std::bad_alloc&) {
        // The lock's scope has unwound by now: the store is free again.
        return fail(request, out, err, "out of memory");
    }
}

}  // namespace detail

int run_config(const ConfigRequest& request, const Context& context,
               std::ostream& out, std::ostream& err) {
    // C-1 first: nothing is opened for a caller that is not root.
    if (const Status status = require_root(context.credentials); !status.ok()) {
        return fail(request, out, err, status, EXIT_REFUSED);
    }
    if (const std::string_view refused = refused_commit(request, context);
        !refused.empty()) {
        return fail(request, out, err, refused, EXIT_REFUSED);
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
    if (request.command == ConfigCommand::HISTORY) {
        return run_history(request, context, store.value(), out, err);
    }
    if (request.command == ConfigCommand::DIFF) {
        return detail::run_diff(request, context, store.value(), out, err);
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
        case ConfigCommand::COMMIT:
            return detail::run_commit(request, context, store.value(),
                                      lock.value(), out, err);
        case ConfigCommand::ROLLBACK:
            return detail::run_rollback(request, context, store.value(),
                                        lock.value(), out, err);
        case ConfigCommand::HISTORY:
        case ConfigCommand::DIFF:
            // Handled before the lock of a writer is taken.
            break;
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
    times.prompt = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(PROMPT_WAIT).count());
    times.observation = times.earlier_observation;
    // The confirmation and the comment, each bounded.
    times.commit_hold =
        times.validate_hold + 2 * times.prompt + times.observation;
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
           "  config commit [--confirm] [--comment <text>]\n"
           "                       Validates staging/ as validate does,\n"
           "                       shows what the commit does (a reload or\n"
           "                       a restart of the data plane; for a\n"
           "                       restart each output it removes, with its\n"
           "                       on_shutdown action; the processes not\n"
           "                       installed)\n"
           "                       and asks y/yes on the terminal unless\n"
           "                       --confirm is given; asks for the comment\n"
           "                       unless --comment is given. Under sudo the\n"
           "                       author is root: name yourself in the\n"
           "                       comment. Then it makes the tree the\n"
           "                       active version and observes its apply\n"
           "                       for up to " +
           seconds(times.observation) +
           ". A Ctrl-C, SIGTERM or hang-up\n"
           "                       (SIGHUP) before the commit commits\n"
           "                       nothing; after it, it ends the\n"
           "                       observation and records it incomplete.\n"
           "                       Ctrl-Z at a question stops the command\n"
           "                       with the store lock held until it goes\n"
           "                       on: the other config commands wait.\n"
           "                       --json needs --confirm and --comment.\n"
           "  config rollback [<version>] [--confirm] [--comment <text>]\n"
           "                       Makes a new version whose tree equals\n"
           "                       that of <version>, committed as commit\n"
           "                       does, validated again through each\n"
           "                       protocol's check. Without <version> it\n"
           "                       restores the version that was active\n"
           "                       before the current one, as the history's\n"
           "                       last change of active gives it: after a\n"
           "                       switch back at boot, the version that ran\n"
           "                       before it. Once the history has rotated\n"
           "                       that change out, it restores the active\n"
           "                       version's parent as its commit recorded\n"
           "                       it, and says which it used. The\n"
           "                       question names the restored version and,\n"
           "                       if scada-tagd refused it at boot, when\n"
           "                       and why. The comment is asked for or\n"
           "                       given as for commit. It refuses, writing\n"
           "                       nothing, a version no longer in the\n"
           "                       store, the active version, and one that\n"
           "                       holds the active configuration (the same\n"
           "                       config_id). staging/ is not touched.\n"
           "                       --json needs --confirm and --comment.\n"
           "  config history [--limit <n>]\n"
           "                       The history, newest first: each version\n"
           "                       with its time (UTC), author, origin,\n"
           "                       comment and the result of its apply, and\n"
           "                       each switch back at boot. --limit shows\n"
           "                       the newest <n> only. It writes nothing.\n"
           "  config diff [<old> <new>] [--files]\n"
           "                       Compares staging/ (new) against the\n"
           "                       active version (old), or two stored\n"
           "                       versions: the raw trees, not the\n"
           "                       expanded files. Shows each side's\n"
           "                       config_id, the files changed, added and\n"
           "                       removed in byte order of their paths, the\n"
           "                       counts, then a unified diff of each with\n"
           "                       3 lines of context; --files stops after\n"
           "                       the counts. A file that is not text\n"
           "                       (invalid UTF-8, or a control character\n"
           "                       but tab, LF and CR) is shown by its sizes\n"
           "                       and SHA-256, a CR as ^M, an invisible\n"
           "                       or reordering character as its escape\n"
           "                       (\\u202E), a change of\n"
           "                       CRLF against LF alone as \"line ends\n"
           "                       only\". Lines are shown for files of at\n"
           "                       most 1 MiB on both sides, with at most\n"
           "                       2000 changed lines, until 4 MiB of\n"
           "                       differences are shown, and while the\n"
           "                       command's work for line differences\n"
           "                       lasts (about 2 s); past that a file\n"
           "                       is listed with the reason. It holds the\n"
           "                       store lock for about 0.02 s per MiB of\n"
           "                       both trees, plus at most about 2 s of\n"
           "                       line differences (11 s for two trees\n"
           "                       at the limit on x86-64). It holds the\n"
           "                       store lock only while it reads, prints\n"
           "                       after, and writes nothing. Exit 0\n"
           "                       whether the trees differ or not (--json\n"
           "                       says \"identical\"); 2 for a version not\n"
           "                       in the store or nothing staged.\n"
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
           "commit and rollback hold the store lock for up to " +
           seconds(times.commit_hold) + ": as validate, then " +
           seconds(times.prompt) +
           "\n"
           "for each of their two questions and " +
           seconds(times.observation) +
           "\n"
           "for the observation, and the time to copy and sync the tree on\n"
           "top.\n"
           "Another config command waits at most " +
           seconds(times.store_lock_wait) +
           " for the store lock,\n"
           "then fails, naming the command that holds it.\n"
           "A full disk refuses a stage or a commit: nothing is changed\n"
           "then.\n"
           "Exit status: 0 done (for commit: applied, or applied late,\n"
           "with the time taken), 1 the tree was refused, the apply failed\n"
           "or the command failed, 2 refused before any work (not root; for\n"
           "commit and rollback also not confirmed, no comment, --json\n"
           "without --confirm or --comment; for rollback also a version that\n"
           "cannot be restored),\n"
           "3 committed and active but not applied by every running service\n"
           "within 30 s (also when its apply could not be observed: the next\n"
           "config command observes it).\n"
           "A commit that keeps the tag set is a reload, which the running\n"
           "services apply at once. A commit that changes the tag set is a\n"
           "generation change: scada-tagd builds the new generation while it\n"
           "runs, and the services move to it.\n";
}

}  // namespace scada::confctl
