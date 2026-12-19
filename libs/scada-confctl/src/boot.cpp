// The boot oneshots (configuration schemas 13, 0.16; decision D-215).

#include "scada/confctl/boot.h"

#include "commit.h"
#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/refused.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/caller.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/flows.h"
#include "scada/confctl/locks.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <fcntl.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {

namespace {

// The part of a oneshot's start that no limit bounds (BootTimes).
constexpr std::uint64_t BOOT_ALLOWANCE_SECONDS = 60;

constexpr std::string_view MESSAGE_ID_KEY = "MESSAGE_ID";
constexpr std::string_view VERSION_KEY = "VERSION";
constexpr std::string_view TARGET_KEY = "TARGET";
constexpr std::string_view PROTOCOLS_KEY = "PROTOCOLS";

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
                                .comment = std::string("first start"),
                                .version = {},
                                .limit = {},
                                .old_version = {},
                                .new_version = {},
                                .files_only = false};
    std::ostringstream out;
    std::ostringstream err;
    const int code = detail::run_commit(
        request, context, store, lock,
        detail::CommitSource{.tree = context.initial_tree,
                             .origin = confstore::Origin::INITIAL,
                             .allow_active_tree = false,
                             .observe = false,
                             .rollback_of = std::nullopt,
                             .refused_at_boot = {},
                             .remove_rechecked = false},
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

// The check before the first write: a generation that exists stops the
// switch back (13.5).
Status no_generation(confcommit::ReportSource& reports) {
    if (reports.generation_hash().has_value()) {
        return {StatusCode::FAILED_PRECONDITION,
                "a generation of the tag database exists now: nothing moved"};
    }
    return {};
}

// No version to switch back to (13.5): the ERROR with its MESSAGE_ID, and
// `--observe` exits 3, not restarted.
int no_target(Logger& log, confstore::VersionNumber refused,
              const std::string& message) {
    log.log(LogLevel::ERROR, message,
            {{MESSAGE_ID_KEY, MESSAGE_NO_TARGET},
             {VERSION_KEY, std::to_string(refused)}});
    return BOOT_NO_TARGET;
}

// The record of a version newer than `before` whose apply failed, from
// `apply.json`; none if it holds anything else or cannot be read.
std::optional<confstore::ApplyRecord> failed_apply_after(
    const confstore::Store& store, confstore::VersionNumber before) {
    const Result<std::string> text = confstore::read_file_at(
        store.descriptor(), std::string(confstore::APPLY_FILE),
        confstore::MAX_APPLY_BYTES);
    if (!text.ok()) {
        return std::nullopt;
    }
    Result<confstore::ApplyRecord> record =
        confstore::read_apply_record(text.value());
    if (!record.ok() || record.value().version <= before ||
        record.value().state != confstore::ApplyState::FAILED) {
        return std::nullopt;
    }
    return std::move(record).value();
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
    // At most one switch back per boot, whichever version (13.5): a target
    // refused in the same boot waits for the next one.
    const Result<bool> done = confcommit::switched_back_in_boot(store, boot_id);
    if (!done.ok()) {
        note(log, LogLevel::ERROR, done.status().message());
        return BOOT_FAILED;
    }
    if (done.value()) {
        return BOOT_OK;
    }
    const Result<std::optional<confstore::VersionNumber>> target =
        confcommit::last_good_version(store, refused);
    if (!target.ok()) {
        note(log, LogLevel::ERROR, target.status().message());
        return BOOT_FAILED;
    }
    const std::optional<confstore::VersionNumber>& good = target.value();
    if (!good.has_value()) {
        return no_target(log, refused,
                         "scada-tagd refused the tag set of the active version "
                         "and no version that was applied and not refused at "
                         "boot remains: no switch back; the unit has no data "
                         "plane until a commit fixes it");
    }
    const confstore::VersionNumber back_to = good.value_or(refused);
    const confcommit::BootSwitchRequest request{
        .refused = refused,
        .target = back_to,
        .boot_id = boot_id,
        .now_ms = context.now_ms(),
        .before_first_write = [&context] {
            return no_generation(*context.reports);
        }};
    const Result<confcommit::BootSwitchOutcome> outcome =
        confcommit::switch_back_at_boot(store, lock, request, context.owner,
                                        *context.ops);
    if (!outcome.ok()) {
        note(log, LogLevel::ERROR, outcome.status().message());
        return BOOT_FAILED;
    }
    if (outcome.value().no_target) {
        // Retention removed it, or it cannot be read: no target, and a
        // restart would not bring it back (13.5).
        return no_target(log, refused,
                         "scada-tagd refused the tag set of the active version "
                         "and version " +
                             std::to_string(back_to) +
                             ", the newest applied and not refused at boot, no "
                             "longer opens: no switch back; the unit has no "
                             "data plane until a commit fixes it");
    }
    if (outcome.value().withheld) {
        note(log, LogLevel::INFO,
             std::string("no switch back: ")
                 .append(outcome.value().withheld_status.message()));
        return BOOT_OK;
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

// The executable of `protocol`'s checker (13.1): `scada-io` for `io`,
// `scada-drv-<protocol>` for a driver.
std::filesystem::path checker_of(const Context& context,
                                 std::string_view protocol) {
    if (protocol == "io") {
        return context.driver_dir / "scada-io";
    }
    return context.driver_dir / ("scada-drv-" + std::string(protocol));
}

// The build of the installed checker at `path` (D-212), none if it cannot be
// read: a missing or unreadable driver counts as changed, and its check
// then says why.

// The expanded file of `process` in the version open on `version`, for its
// table of files: the places its check may name.
Result<conf::ReceivedExpanded> expanded_of(int version,
                                           const std::string& process) {
    const std::string name(confstore::EXPANDED_DIR);
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd expanded(::openat(version, name.c_str(), FLAGS));
    if (!expanded.valid()) {
        return Status(StatusCode::IO_ERROR,
                      "the active version's expanded/ cannot be opened");
    }
    const Result<std::string> text = confstore::read_file_at(
        expanded.get(), process + ".json", conf::EXPANDED_MAX_BYTES);
    if (!text.ok()) {
        return text.status();
    }
    const Result<conf::ExpandedConfig> loaded =
        conf::load_expanded_config(text.value(), process);
    if (!loaded.ok()) {
        return Status(StatusCode::DATA_CORRUPT,
                      "an expanded file of the active version cannot be read");
    }
    const std::span<const std::string> files =
        loaded.value().tree.document.files();
    return conf::ReceivedExpanded{
        .process = process,
        .files = std::vector<std::string>(files.begin(), files.end()),
        .generation_change_limit_ns = 0};
}

// The checks of `changed` on the active version open on `version`, under
// the host lock (13.1).
Result<conf::Report> check_again(
    const Context& context, const confstore::Store& store,
    const confstore::StoreLock& lock, int version,
    const std::vector<conf::ReceivedExpanded>& changed, Logger& log) {
    Result<confchild::HostLock> host = take_host_lock_under(
        store, lock, context.host_lock, context.host_lock_wait);
    if (!host.ok()) {
        return host.status();
    }
    const Setups setup = setups(context, host.value());
    Result<std::unique_ptr<conf::ProcessCheckRunner>> runner =
        conf::ProcessCheckRunner::create(setup.checks);
    if (!runner.ok()) {
        return runner.status();
    }
    conf::Report report;
    const Status checked =
        conf::run_checks_from(report, version, changed, *runner.value(),
                              /*offline=*/false);
    note_lines(log, LogLevel::INFO, runner.value()->last_errors());
    if (!checked.ok()) {
        return checked;
    }
    return report;
}

// Step 4 of `--observe`: the check after a driver update (13.1). Each
// protocol whose installed checker's build is not the one `meta.json`
// records is checked again on the active version.
int driver_update_step(const Context& context, const confstore::Store& store,
                       const confstore::StoreLock& lock, Logger& log) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND ? BOOT_OK
                                                               : BOOT_FAILED;
    }
    std::vector<conf::ReceivedExpanded> changed;
    std::string protocols;
    for (const confstore::CheckedBuild& checked : active.value().meta.checked) {
        if (build_at(checker_of(context, checked.protocol)) == checked.build) {
            continue;
        }
        const std::string process = checked.protocol == "io"
                                        ? std::string("io")
                                        : "drv-" + checked.protocol;
        Result<conf::ReceivedExpanded> expanded =
            expanded_of(active.value().dir.get(), process);
        if (!expanded.ok()) {
            note(log, LogLevel::ERROR, expanded.status().message());
            return BOOT_FAILED;
        }
        changed.push_back(std::move(expanded).value());
        protocols += (protocols.empty() ? "" : ", ") + checked.protocol;
    }
    if (changed.empty()) {
        return BOOT_OK;
    }
    const std::string version = std::to_string(active.value().number);
    note(log, LogLevel::NOTICE,
         "the driver of " + protocols + " changed since version " + version +
             " was checked: checking it again");
    const Result<conf::Report> report = check_again(
        context, store, lock, active.value().dir.get(), changed, log);
    if (!report.ok()) {
        note(log, LogLevel::ERROR, report.status().message());
        return BOOT_FAILED;
    }
    if (conf::passed(report.value())) {
        note(log, LogLevel::NOTICE,
             "version " + version + " passes the check of the new driver of " +
                 protocols);
        return BOOT_OK;
    }
    for (const conf::Diagnostic& error : report.value().errors) {
        note(log, LogLevel::ERROR, conf::format(error));
    }
    log.log(LogLevel::ERROR,
            "the driver update refuses the active version: roll the update "
            "back; the old driver ran the tree it checked",
            {{MESSAGE_ID_KEY, MESSAGE_CHECK_REFUSED},
             {VERSION_KEY, version},
             {PROTOCOLS_KEY, protocols}});
    return BOOT_CHECK_REFUSED;
}

// The tag set of the version open on `version`.
Result<scada::tag::TagSet> tag_set_of(int version) {
    const Result<std::string> text =
        confstore::read_file_at(version, std::string(confstore::TAG_SET_FILE),
                                scada::tag::MAX_TAG_SET_JSON_BYTES);
    if (!text.ok()) {
        return text.status();
    }
    std::string detail;
    Result<scada::tag::TagSet> set =
        scada::tag::parse_tag_set_json(text.value(), detail);
    if (!set.ok()) {
        return Status(StatusCode::DATA_CORRUPT,
                      "the active version's tag set cannot be read");
    }
    return set;
}

// The generated tags this build makes from the active tree against those of
// its stored tag set (13.3, D-271): the names added, removed, and kept with
// another owner, type or flag. Names come from the tag sets: outside input
// for the log only.
struct TagChange {
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::vector<std::string> changed;
};

bool any_change(const TagChange& change) noexcept {
    return !change.added.empty() || !change.removed.empty() ||
           !change.changed.empty();
}

// The owner, type and flags of a tag, as one comparable text.
std::string tag_shape(const scada::tag::TagDefinition& tag) {
    return tag.owner + '|' + std::to_string(static_cast<int>(tag.type)) + '|' +
           (tag.retain ? 'r' : '-') + (tag.retain_now ? 'n' : '-') +
           (tag.writable_by_command ? 'w' : '-');
}

TagChange compare_tags(const scada::tag::TagSet& stored,
                       const scada::tag::TagSet& made) {
    std::map<std::string, std::string, std::less<>> before;
    for (const scada::tag::TagDefinition& tag : stored.tags) {
        before.emplace(tag.name, tag_shape(tag));
    }
    TagChange change;
    for (const scada::tag::TagDefinition& tag : made.tags) {
        const auto found = before.find(tag.name);
        if (found == before.end()) {
            change.added.push_back(tag.name);
        } else {
            if (found->second != tag_shape(tag)) {
                change.changed.push_back(tag.name);
            }
            before.erase(found);
        }
    }
    for (const auto& [name, shape] : before) {
        change.removed.push_back(name);
    }
    return change;
}

// At most this many names of each kind are logged.
constexpr std::size_t MAX_NAMES_LOGGED = 5;

std::string names_of(const std::vector<std::string>& names) {
    std::string text;
    for (std::size_t i = 0; i < names.size() && i < MAX_NAMES_LOGGED; ++i) {
        text += (i == 0 ? "" : ", ") + names[i];
    }
    if (names.size() > MAX_NAMES_LOGGED) {
        text += ", ...";
    }
    return text;
}

std::string text_of(const TagChange& change) {
    std::string text = std::to_string(change.added.size()) + " added, " +
                       std::to_string(change.removed.size()) + " removed, " +
                       std::to_string(change.changed.size()) + " changed";
    for (const auto& [label, names] :
         {std::pair<std::string_view, const std::vector<std::string>*>{
              "added", &change.added},
          {"removed", &change.removed},
          {"changed", &change.changed}}) {
        if (!names->empty()) {
            text += "; ";
            text += label;
            text += ": " + names_of(*names);
        }
    }
    return text;
}

// The validator recorded for the version open on `version` (`validator`,
// D-271), or none: a version made before 0.21, or a record that cannot be
// read, which counts as another validator.
std::optional<confstore::ValidatorIdentity> recorded_validator(int version) {
    const Result<std::string> text =
        confstore::read_file_at(version, std::string(confstore::VALIDATOR_FILE),
                                confstore::MAX_VALIDATOR_BYTES);
    if (!text.ok()) {
        return std::nullopt;
    }
    const Result<confstore::ValidatorIdentity> identity =
        confstore::read_validator(text.value());
    if (!identity.ok()) {
        return std::nullopt;
    }
    return identity.value();
}

// What an automatic commit commits for (13.2, 13.3; D-271): the uids that
// changed, whether the format did, and the generated tags that did.
struct AutomaticReason {
    std::vector<std::string> uids;
    bool format = false;
    TagChange tags;
};

bool any_reason(const AutomaticReason& reason) noexcept {
    return !reason.uids.empty() || reason.format || any_change(reason.tags);
}

// A uid change names the commit, then a format change, then the tags.
confstore::Origin origin_of(const AutomaticReason& reason) noexcept {
    if (!reason.uids.empty()) {
        return confstore::Origin::UID;
    }
    return reason.format ? confstore::Origin::FORMAT
                         : confstore::Origin::GENERATED;
}

std::string comment_of(const AutomaticReason& reason) {
    std::string comment;
    const auto add = [&comment](std::string_view part) {
        comment += (comment.empty() ? "" : "; ") + std::string(part);
    };
    if (!reason.uids.empty()) {
        add("service uid changed");
    }
    if (reason.format) {
        add("expanded format changed");
    }
    if (any_change(reason.tags)) {
        add("generated tags changed");
    }
    return comment;
}

// Only the generated tags: the refusal has a record of its own (D-271).
bool only_tags(const AutomaticReason& reason) noexcept {
    return reason.uids.empty() && !reason.format && any_change(reason.tags);
}

Result<AutomaticReason> automatic_reason(const Context& context,
                                         const confstore::Version& active) {
    AutomaticReason reason;
    reason.format =
        active.meta.expanded_format != conf::EXPANDED_FORMAT_VERSION;
    if (context.users == nullptr) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "no user database to look the service uids up in");
    }
    const Result<scada::tag::TagSet> set = tag_set_of(active.dir.get());
    if (!set.ok()) {
        return set.status();
    }
    Result<std::vector<std::string>> uids =
        changed_uids(*context.users, set.value());
    if (!uids.ok()) {
        return uids.status();
    }
    reason.uids = std::move(uids).value();
    return reason;
}

// The active tree copied into `rechecked.tmp/`, or the exit status if not.
int copy_active(const Context& context, const confstore::Store& store,
                const confstore::StoreLock& lock,
                const confstore::Version& active, Logger& log) {
    const std::string name(confstore::TREE_DIR);
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd tree(::openat(active.dir.get(), name.c_str(), FLAGS));
    if (!tree.valid()) {
        note(log, LogLevel::ERROR,
             "the active version's tree cannot be opened");
        return BOOT_FAILED;
    }
    const Result<StageOutcome> copied =
        write_rechecked(context, store, lock, tree.get());
    if (!copied.ok()) {
        note(log, LogLevel::ERROR, copied.status().message());
        return BOOT_FAILED;
    }
    if (!copied.value().staged) {
        for (const conf::Diagnostic& error : copied.value().report.errors) {
            note(log, LogLevel::ERROR, conf::format(error));
        }
        return BOOT_AUTOMATIC_REFUSED;
    }
    return BOOT_OK;
}

// What this build makes of the tree in `rechecked.tmp/` (D-271): validated
// by the validation child into a private directory, never into the store,
// with no check of stage 7 (the commit runs those), and its tag set read
// there and compared with `stored`.
struct Regenerated {
    bool accepted = false;
    conf::Report report;
    TagChange tags;
};

Result<Regenerated> regenerate(const Context& context,
                               const confstore::Store& store,
                               const confstore::StoreLock& lock,
                               const scada::tag::TagSet& stored) {
    Result<confchild::HostLock> host = take_host_lock_under(
        store, lock, context.host_lock, context.host_lock_wait);
    if (!host.ok()) {
        return host.status();
    }
    Setups setup = setups(context, host.value());
    setup.child.staging = context.store_root / confstore::RECHECKED_TMP;
    Regenerated out;
    const conf::ValidatedFiles compare = [&stored, &out](
                                             int dir, conf::ChildValidation&) {
        const Result<std::string> text =
            confstore::read_file_at(dir, std::string(confstore::TAG_SET_FILE),
                                    scada::tag::MAX_TAG_SET_JSON_BYTES);
        if (!text.ok()) {
            return text.status();
        }
        std::string detail;
        const Result<scada::tag::TagSet> made =
            scada::tag::parse_tag_set_json(text.value(), detail);
        if (!made.ok()) {
            return Status(StatusCode::DATA_CORRUPT,
                          "the tag set this build made cannot be read back");
        }
        out.tags = compare_tags(stored, made.value());
        return Status{};
    };
    Result<conf::ChildValidation> validated = conf::validate_only_in_child(
        setup.child, context.temporary_parent, compare);
    if (!validated.ok()) {
        return validated.status();
    }
    out.accepted =
        validated.value().accepted && conf::passed(validated.value().report);
    out.report = std::move(validated.value().report);
    return out;
}

// The record of a refusal of step 3: its own when only the generated tags
// were the reason, or when this build refuses the active tree (D-271);
// that of the uid and format commits otherwise. Status 4 either way, so
// `RestartPreventExitStatus=` is unchanged (the lead's ruling).
std::string_view refusal_id(const AutomaticReason& reason) noexcept {
    return only_tags(reason) ? MESSAGE_GENERATED_REFUSED
                             : MESSAGE_AUTOMATIC_REFUSED;
}

int refused(Logger& log, std::string_view message_id,
            const std::string& message, confstore::VersionNumber active) {
    log.log(
        LogLevel::ERROR, message,
        {{MESSAGE_ID_KEY, message_id}, {VERSION_KEY, std::to_string(active)}});
    return BOOT_AUTOMATIC_REFUSED;
}

// Whether the generated tags are made again (D-271): only when the
// installed validator is not the one that validated the version open on
// `version`, or none is recorded there (a version made before 0.21), so that
// ordinary starts skip the validation, which takes 9 s at the point limit
// and about 90 s for the largest tree accepted. A validator that cannot be
// looked at cannot validate either: not compared, with a WARNING; a commit
// would fail the same way.
bool validator_changed(const Context& context, int version, Logger& log) {
    const std::optional<confstore::ValidatorIdentity> validator =
        identity_at(context.validation_executable);
    if (!validator.has_value()) {
        note(log, LogLevel::WARNING,
             "the validator cannot be looked at: the generated tags are not "
             "compared");
        return false;
    }
    return recorded_validator(version) != validator;
}

// The tree in `rechecked.tmp/` validated by this build and its generated
// tags compared with those of `active` into `reason.tags` (D-271). BOOT_OK
// then, BOOT_FAILED for a failure of the step, or BOOT_AUTOMATIC_REFUSED,
// logged, when this build refuses the tree and nothing else is a reason:
// the update's fault, which a person must look at.
int compare_tags(const Context& context, const confstore::Store& store,
                 const confstore::StoreLock& lock,
                 const confstore::Version& active, AutomaticReason& reason,
                 Logger& log) {
    const Result<scada::tag::TagSet> stored = tag_set_of(active.dir.get());
    Result<Regenerated> made =
        stored.ok() ? regenerate(context, store, lock, stored.value())
                    : Result<Regenerated>(stored.status());
    if (!made.ok()) {
        note(log, LogLevel::ERROR, made.status().message());
        return BOOT_FAILED;
    }
    if (made.value().accepted) {
        reason.tags = std::move(made.value().tags);
        return BOOT_OK;
    }
    if (any_reason(reason)) {
        return BOOT_OK;  // the commit refuses it, with its own record
    }
    for (const conf::Diagnostic& error : made.value().report.errors) {
        note(log, LogLevel::ERROR, conf::format(error));
    }
    static_cast<void>(remove_rechecked(context, store, lock));
    return refused(log, MESSAGE_GENERATED_REFUSED,
                   "this build refuses the active tree: active stays as it is",
                   active.number);
}

// Step 3 of `--observe`: the automatic commit of a changed uid, expanded
// format or generated tags (13.2, 13.3, 0.16; D-271), from `rechecked.tmp/`.
// The active tree is copied there and validated by this build at every
// start, to compare the generated tags; it is committed only for a reason.
int automatic_commit_step(const Context& context, const confstore::Store& store,
                          const confstore::StoreLock& lock, Logger& log) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND ? BOOT_OK
                                                               : BOOT_FAILED;
    }
    Result<AutomaticReason> found = automatic_reason(context, active.value());
    if (!found.ok()) {
        note(log, LogLevel::ERROR, found.status().message());
        return BOOT_FAILED;
    }
    AutomaticReason& reason = found.value();
    const confstore::VersionNumber before = active.value().number;
    const bool regenerate_tags =
        validator_changed(context, active.value().dir.get(), log);
    if (!regenerate_tags && !any_reason(reason)) {
        return BOOT_OK;
    }
    int code = copy_active(context, store, lock, active.value(), log);
    if (code == BOOT_OK && regenerate_tags) {
        code = compare_tags(context, store, lock, active.value(), reason, log);
        if (code == BOOT_AUTOMATIC_REFUSED) {
            return code;
        }
    }
    if (code == BOOT_OK && !any_reason(reason)) {
        if (const Status removed = remove_rechecked(context, store, lock);
            !removed.ok()) {
            note(log, LogLevel::ERROR, removed.message());
            return BOOT_FAILED;
        }
        return BOOT_OK;
    }
    for (const std::string& uid : reason.uids) {
        note(log, LogLevel::NOTICE, "service uid changed: " + uid);
    }
    if (reason.format) {
        note(log, LogLevel::NOTICE,
             "expanded format changed: " + active.value().meta.expanded_format +
                 " -> " + std::string(conf::EXPANDED_FORMAT_VERSION));
    }
    if (any_change(reason.tags)) {
        note(log, LogLevel::NOTICE,
             "generated tags changed: " + text_of(reason.tags));
    }
    if (code == BOOT_OK) {
        const ConfigRequest request{.command = ConfigCommand::COMMIT,
                                    .source = {},
                                    .json = false,
                                    .confirm = true,
                                    .comment = comment_of(reason),
                                    .version = {},
                                    .limit = {},
                                    .old_version = {},
                                    .new_version = {},
                                    .files_only = false};
        std::ostringstream out;
        std::ostringstream err;
        static_cast<void>(detail::run_commit(
            request, context, store, lock,
            detail::CommitSource{
                .tree = context.store_root / confstore::RECHECKED_TMP,
                .origin = origin_of(reason),
                .allow_active_tree = true,
                .observe = true,
                .rollback_of = std::nullopt,
                .refused_at_boot = {},
                .remove_rechecked = true},
            out, err));
        note_lines(log, LogLevel::INFO, out.str());
        note_lines(log, LogLevel::INFO, err.str());
    }
    if (const Status removed = remove_rechecked(context, store, lock);
        !removed.ok()) {
        note(log, LogLevel::ERROR, removed.message());
    }
    if (code == BOOT_FAILED) {
        return code;
    }
    // Committed if `active` moved to a new version; the apply's result,
    // whatever it is, is recorded.
    const Result<confstore::VersionNumber> now = store.active_number();
    if (code == BOOT_OK && now.ok() && now.value() > before) {
        log.log(LogLevel::NOTICE,
                "automatic commit of the active tree: " + comment_of(reason),
                {{MESSAGE_ID_KEY, MESSAGE_AUTOMATIC_COMMIT},
                 {VERSION_KEY, std::to_string(now.value())}});
        return BOOT_OK;
    }
    // Committed, but its apply failed and the observer switched `active`
    // back (13.5): the failed apply it is, not a refused commit. `active`
    // stays as it was either way, which is status 4 (13).
    if (const std::optional<confstore::ApplyRecord> failed =
            failed_apply_after(store, before);
        code == BOOT_OK && failed.has_value()) {
        return refused(log, refusal_id(reason),
                       "the automatic commit made version " +
                           std::to_string(failed->version) +
                           ", which failed to apply: active was switched back "
                           "and stays as it is; a service whose uid changed, "
                           "or a driver that needs the new tags, waits for a "
                           "commit",
                       before);
    }
    return refused(log, refusal_id(reason),
                   "the automatic commit of the active tree was refused: "
                   "active stays as it is; a service whose uid changed, or a "
                   "driver that needs the new tags, waits for a commit",
                   before);
}

}  // namespace

Result<std::vector<std::string>> changed_uids(
    const conf::UidLookup& users, const scada::tag::TagSet& tag_set) {
    constexpr std::string_view SERVICE_PREFIX = "scada-";
    std::vector<std::string> changed;
    std::map<std::uint32_t, std::string> by_uid;
    for (const scada::tag::ProcessDefinition& process : tag_set.processes) {
        const Result<std::optional<std::uint32_t>> found =
            users.uid_of(std::string(SERVICE_PREFIX) + process.name);
        if (!found.ok()) {
            return found.status();
        }
        const std::optional<std::uint32_t>& uid = found.value();
        const bool usable =
            uid.has_value() && uid.value_or(0) != 0 &&
            uid.value_or(0) <= scada::tag::MAX_UID &&
            by_uid.try_emplace(uid.value_or(0), process.name).second;
        if (!usable || uid.value_or(0) != process.uid) {
            changed.push_back(process.name + ": " +
                              std::to_string(process.uid) + " -> " +
                              (uid.has_value() ? std::to_string(uid.value_or(0))
                                               : std::string("no user")) +
                              (usable ? "" : " (not usable)"));
        }
    }
    return changed;
}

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

namespace {

// The unit's context for a oneshot, or none with the reason logged.
template <typename Run>
int on_unit(Logger& log, Run run) {
    if (const Status status = require_root(process_credentials());
        !status.ok()) {
        note(log, LogLevel::ERROR, status.message());
        return BOOT_FAILED;
    }
    UnitContext unit;
    if (const Status status = unit.load(); !status.ok()) {
        note(log, LogLevel::ERROR, "the unit's context cannot be loaded");
        note(log, LogLevel::ERROR, status.message());
        return BOOT_FAILED;
    }
    return run(unit.context(), log);
}

}  // namespace

int run_recover_on_unit(Logger& log) {
    return on_unit(log, run_recover);
}

int run_observe_on_unit(Logger& log) {
    return on_unit(log, run_observe);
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
    confcommit::RecoveryReport recovered;
    if (const Status status = confcommit::recover_into(
            store, lock, context.now_ms(), context.owner,
            /*after_boot=*/false, recovered, *context.ops);
        !status.ok()) {
        // A switch back at boot left by a crash, whose entry this finisher
        // could not write either: nothing moved (13.5), exit 5.
        if (recovered.boot_switch_not_recorded) {
            note(log, LogLevel::ERROR, status.message(), MESSAGE_NOT_RECORDED);
            return BOOT_NOT_RECORDED;
        }
        note(log, LogLevel::ERROR, status.message());
        return BOOT_FAILED;
    }
    note_recovery(log, recovered);
    if (const Status status = finish_started(context, store, lock, log);
        !status.ok()) {
        note(log, LogLevel::ERROR, status.message());
        return BOOT_FAILED;
    }
    // The first step that ends with a status other than 0 ends
    // `--observe` (13, 0.16): 3 or 5 here skip the automatic commits.
    if (const int switched = switch_back_step(context, store, lock, log);
        switched != BOOT_OK) {
        return switched;
    }
    if (const int committed = automatic_commit_step(context, store, lock, log);
        committed != BOOT_OK) {
        return committed;
    }
    return driver_update_step(context, store, lock, log);
}

BootTimes boot_times() {
    const LockTimes times = lock_times();
    BootTimes boot;
    boot.allowance = BOOT_ALLOWANCE_SECONDS;
    boot.host_lock_wait = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            confchild::DEFAULT_LOCK_WAIT)
            .count());
    boot.recover = times.store_lock_wait + boot.host_lock_wait +
                   times.validate_host_hold + boot.allowance;
    boot.observe = times.store_lock_wait + times.earlier_observation +
                   boot.host_lock_wait + times.validate_host_hold +
                   times.observation + boot.host_lock_wait + times.checks +
                   boot.allowance;
    return boot;
}

}  // namespace scada::confctl
