// The boot oneshots (configuration schemas 13, 0.16; decision D-215).

#include "scada/confctl/boot.h"

#include "commit.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace scada::confctl {

namespace {

constexpr std::string_view MESSAGE_ID_KEY = "MESSAGE_ID";
constexpr std::string_view VERSION_KEY = "VERSION";
constexpr std::string_view TARGET_KEY = "TARGET";

void note(Logger& log, LogLevel level, std::string_view message) {
    log.log(level, message);
}

void note(Logger& log, LogLevel level, std::string_view message,
          std::string_view message_id) {
    log.log(level, message, {{MESSAGE_ID_KEY, message_id}});
}

// Each line of `text` as one record.
void note_lines(Logger& log, LogLevel level, const std::string& text) {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty()) {
            note(log, level, line);
        }
    }
}

// The store opened and its lock taken for `command`, or why not, logged.
struct Opened {
    std::optional<confstore::Store> store;
    std::optional<confstore::StoreLock> lock;
};

Opened open_store(const Context& context, std::string_view command,
                  Logger& log) {
    Opened opened;
    if (const Status status = require_root(context.credentials); !status.ok()) {
        note(log, LogLevel::ERROR, status.message());
        return opened;
    }
    Result<confstore::Store> store =
        confstore::Store::open(context.store_root.string());
    if (!store.ok()) {
        note(log, LogLevel::ERROR, "the configuration store cannot be opened");
        note(log, LogLevel::ERROR, store.status().message());
        return opened;
    }
    Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store.value(), std::string(command), context.store_lock_wait);
    if (!lock.ok()) {
        note(log, LogLevel::ERROR, "the store lock cannot be taken");
        note(log, LogLevel::ERROR, lock.status().message());
        return opened;
    }
    opened.store.emplace(std::move(store).value());
    opened.lock.emplace(std::move(lock).value());
    return opened;
}

void note_recovery(Logger& log, const confcommit::RecoveryReport& report) {
    for (const std::string& entry : report.removed_entries) {
        note(log, LogLevel::INFO, "recovery removed " + entry);
    }
    for (const confstore::VersionNumber version : report.not_applied) {
        note(log, LogLevel::NOTICE,
             "recovery recorded version " + std::to_string(version) +
                 " as not applied: a power cut or a kill stopped its commit");
    }
    if (report.switched_back_to.has_value()) {
        note(log, LogLevel::NOTICE,
             "recovery completed a switch back to version " +
                 std::to_string(*report.switched_back_to));
    }
}

// Whether the store never held a version: no `active`, and the next
// number is 1 (no version, no history).
Result<bool> never_committed(const confstore::Store& store) {
    const Result<confstore::VersionNumber> active = store.active_number();
    if (active.ok()) {
        return false;
    }
    if (active.status().code() != StatusCode::NOT_FOUND) {
        return active.status();
    }
    const Result<confstore::VersionNumber> next =
        confcommit::next_version_number(store);
    if (!next.ok()) {
        return next.status();
    }
    return next.value() == 1;
}

// The first commit (13.5): the installed tree, validated through stage 7,
// committed as version 1 and not observed.
int first_commit(const Context& context, const confstore::Store& store,
                 const confstore::StoreLock& lock, Logger& log) {
    note(log, LogLevel::NOTICE,
         "first start: committing the installed tree " +
             context.initial_tree.string());
    const ConfigRequest request{.command = ConfigCommand::COMMIT,
                                .source = {},
                                .json = false,
                                .confirm = true,
                                .comment = std::string("first start")};
    std::ostringstream out;
    std::ostringstream err;
    const int code = detail::run_commit(
        request, context, store, lock,
        detail::CommitSource{.tree = context.initial_tree,
                             .origin = confstore::Origin::INITIAL,
                             .allow_active_tree = false,
                             .observe = false},
        out, err);
    const LogLevel level = code == EXIT_OK ? LogLevel::INFO : LogLevel::ERROR;
    note_lines(log, level, out.str());
    note_lines(log, level, err.str());
    if (code != EXIT_OK) {
        note(log, LogLevel::ERROR,
             "the first commit was refused: nothing was committed; the "
             "services wait for a version",
             MESSAGE_FIRST_COMMIT_REFUSED);
        return BOOT_FAILED;
    }
    return BOOT_OK;
}

// Step 1 of `--observe`: an apply left `started`, observed again from now
// and recorded "after restart" (13.5).
Status finish_started(const Context& context, const confstore::Store& store,
                      const confstore::StoreLock& lock, Logger& log) {
    confcommit::ObserveSetup setup;
    setup.refused = context.refused;
    setup.after_restart = true;
    const Result<std::optional<confcommit::ObservedApply>> finished =
        confcommit::finish_earlier_apply(store, lock, *context.reports,
                                         *context.observer_clock, setup,
                                         context.owner, *context.ops);
    if (!finished.ok()) {
        return finished.status();
    }
    if (const std::optional<confcommit::ObservedApply>& observed =
            finished.value();
        observed.has_value()) {
        note(log, LogLevel::NOTICE,
             "the apply of version " + std::to_string(observed->version) +
                 " was observed after the boot: " +
                 std::string(confstore::to_text(observed->result)));
    }
    return {};
}

// A request's last look: a generation that exists now stops the move.
Status no_generation(confcommit::ReportSource& reports) {
    if (reports.generation_hash().has_value()) {
        return {StatusCode::FAILED_PRECONDITION,
                "a generation of the tag database exists now: nothing moved"};
    }
    return {};
}

// Step 2 of `--observe`: the switch back at boot (13.5, 0.16).
int switch_back_step(const Context& context, const confstore::Store& store,
                     const confstore::StoreLock& lock, Logger& log) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND ? BOOT_OK
                                                               : BOOT_FAILED;
    }
    const confstore::VersionNumber refused = active.value().number;
    const confcommit::RefusalReading reading = confcommit::read_tagd_refusal(
        context.refused, active.value().meta.config_hash);
    if (!reading.record.has_value()) {
        if (!reading.ignored.empty()) {
            note(log, LogLevel::WARNING,
                 "a refusal record of scada-tagd was not taken: " +
                     reading.ignored);
        }
        return BOOT_OK;
    }
    if (const Status status = no_generation(*context.reports); !status.ok()) {
        note(log, LogLevel::INFO,
             "scada-tagd's refusal record is there, but a generation exists: "
             "no switch back");
        return BOOT_OK;
    }
    const std::string& boot_id = reading.record->boot_id;
    const Result<bool> done =
        confcommit::switched_back_in_boot(store, refused, boot_id);
    if (!done.ok()) {
        note(log, LogLevel::ERROR, done.status().message());
        return BOOT_FAILED;
    }
    if (done.value()) {
        return BOOT_OK;
    }
    const Result<std::optional<confstore::VersionNumber>> target =
        confcommit::last_good_version(store);
    if (!target.ok()) {
        note(log, LogLevel::ERROR, target.status().message());
        return BOOT_FAILED;
    }
    const std::optional<confstore::VersionNumber>& good = target.value();
    if (!good.has_value() || good.value_or(refused) == refused) {
        log.log(LogLevel::ERROR,
                "scada-tagd refused the tag set of the active version and no "
                "version was ever applied: no switch back; the unit has no "
                "data plane until a commit fixes it",
                {{MESSAGE_ID_KEY, MESSAGE_NO_TARGET},
                 {VERSION_KEY, std::to_string(refused)}});
        return BOOT_NO_TARGET;
    }
    const confstore::VersionNumber back_to = good.value_or(refused);
    const confcommit::BootSwitchRequest request{
        .refused = refused,
        .target = back_to,
        .boot_id = boot_id,
        .now_ms = context.now_ms(),
        .before_move = [&context] { return no_generation(*context.reports); }};
    const Result<confcommit::BootSwitchOutcome> outcome =
        confcommit::switch_back_at_boot(store, lock, request, context.owner,
                                        *context.ops);
    if (!outcome.ok()) {
        note(log, LogLevel::ERROR, outcome.status().message());
        return BOOT_FAILED;
    }
    if (outcome.value().history_failed) {
        log.log(LogLevel::ERROR,
                "the switch back at boot could not be recorded in the history: "
                "nothing moved; the unit stays on the refused version until "
                "the cause is fixed",
                {{MESSAGE_ID_KEY, MESSAGE_NOT_RECORDED},
                 {VERSION_KEY, std::to_string(refused)},
                 {TARGET_KEY, std::to_string(back_to)}});
        note(log, LogLevel::ERROR, outcome.value().history_status.message());
        return BOOT_NOT_RECORDED;
    }
    if (outcome.value().moved) {
        log.log(LogLevel::NOTICE,
                "scada-tagd refused the tag set of the active version at "
                "boot: active switched back to the last version applied",
                {{MESSAGE_ID_KEY, MESSAGE_SWITCHED_BACK},
                 {VERSION_KEY, std::to_string(refused)},
                 {TARGET_KEY, std::to_string(back_to)}});
    }
    return BOOT_OK;
}

}  // namespace

int run_recover(const Context& context, Logger& log) {
    const Opened opened = open_store(context, "scada-conf --recover", log);
    if (!opened.store.has_value() || !opened.lock.has_value()) {
        return BOOT_FAILED;
    }
    const confstore::Store& store = *opened.store;
    const confstore::StoreLock& lock = *opened.lock;
    const Result<confcommit::RecoveryReport> recovered =
        confcommit::recover(store, lock, context.now_ms(), context.owner,
                            /*after_boot=*/true, *context.ops);
    if (!recovered.ok()) {
        note(log, LogLevel::ERROR, "recovery of the store failed");
        note(log, LogLevel::ERROR, recovered.status().message());
        return BOOT_FAILED;
    }
    note_recovery(log, recovered.value());
    const Result<bool> first = never_committed(store);
    if (!first.ok()) {
        note(log, LogLevel::ERROR, first.status().message());
        return BOOT_FAILED;
    }
    return first.value() ? first_commit(context, store, lock, log) : BOOT_OK;
}

int run_observe(const Context& context, Logger& log) {
    if (context.reports == nullptr || context.observer_clock == nullptr) {
        note(log, LogLevel::ERROR, "no source of the apply's reports");
        return BOOT_FAILED;
    }
    const Opened opened = open_store(context, "scada-conf --observe", log);
    if (!opened.store.has_value() || !opened.lock.has_value()) {
        return BOOT_FAILED;
    }
    const confstore::Store& store = *opened.store;
    const confstore::StoreLock& lock = *opened.lock;
    // As a command does (13.4): it also finishes a switch back at boot that
    // a crashed `--observe` of this boot left.
    const Result<confcommit::RecoveryReport> recovered =
        confcommit::recover(store, lock, context.now_ms(), context.owner,
                            /*after_boot=*/false, *context.ops);
    if (!recovered.ok()) {
        note(log, LogLevel::ERROR, recovered.status().message());
        return BOOT_FAILED;
    }
    note_recovery(log, recovered.value());
    if (const Status status = finish_started(context, store, lock, log);
        !status.ok()) {
        note(log, LogLevel::ERROR, status.message());
        return BOOT_FAILED;
    }
    return switch_back_step(context, store, lock, log);
}

}  // namespace scada::confctl
