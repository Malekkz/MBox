// `scadactl config rollback` (configuration schemas 13.2, 0.18; decision
// D-225): a new version whose tree equals an older one, committed as a
// commit is, from a copy in `rechecked.tmp/` that the validation child can
// read.

#include "commit.h"
#include "output.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/flows.h"
#include "scada/confctl/history.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <fcntl.h>

#include <optional>
#include <ostream>
#include <ranges>
#include <string>
#include <variant>
#include <vector>

namespace scada::confctl::detail {

namespace {

// Whether a `started` entry, or a switch back, of the history made
// `version` active: if so, the history still holds the change of `active`.
bool history_shows_change_to(
    const std::vector<confstore::HistoryEntry>& history,
    confstore::VersionNumber version) {
    for (const confstore::HistoryEntry& entry : history) {
        if (const auto* begun = std::get_if<confstore::StartedEntry>(&entry);
            begun != nullptr && begun->version == version) {
            return true;
        }
        if (const auto* back = std::get_if<confstore::SwitchBackEntry>(&entry);
            back != nullptr && back->target == version) {
            return true;
        }
        if (const auto* result = std::get_if<confstore::ResultEntry>(&entry);
            result != nullptr && result->switched_back_to == version) {
            return true;
        }
    }
    return false;
}

// The version to restore: the request's, or the one active before the
// current one. Once rotation has dropped the history's change of `active`,
// the active version's parent as its commit recorded it (`meta.json`, the
// same as its `started` entry's), and `note` says so (the C++ review of
// PR 279). A message, and nothing, when there is neither.
std::optional<confstore::VersionNumber> restored_version(
    const ConfigRequest& request,
    const std::vector<confstore::HistoryEntry>& history,
    const confstore::Version& active, std::string& refusal, std::string& note) {
    if (request.version.has_value()) {
        return request.version;
    }
    if (const std::optional<confstore::VersionNumber> before =
            active_before(history, active.number);
        before.has_value()) {
        return before;
    }
    if (active.meta.parent.has_value() &&
        !history_shows_change_to(history, active.number)) {
        note = "the history no longer shows how version " +
               std::to_string(active.number) +
               " became active: restoring its parent, version " +
               std::to_string(*active.meta.parent);
        return active.meta.parent;
    }
    refusal = "no version was active before version " +
              std::to_string(active.number) +
              " in the history, and it has no parent: name the version to "
              "restore";
    return std::nullopt;
}

// The newest `switch_back` entry that refused `restored`, said in words,
// or empty: a rollback restores that tree knowingly (D-225).
std::string refused_at_boot(const std::vector<confstore::HistoryEntry>& history,
                            confstore::VersionNumber restored) {
    for (const confstore::HistoryEntry& entry : std::views::reverse(history)) {
        const auto* back = std::get_if<confstore::SwitchBackEntry>(&entry);
        if (back != nullptr && back->refused == restored) {
            return "Version " + std::to_string(restored) +
                   " was refused by scada-tagd at boot " + back->boot_id +
                   " (" + utc_text(back->time_ms) +
                   "), which switched back "
                   "to version " +
                   std::to_string(back->target) + ": " + back->reason;
        }
    }
    return {};
}

// Why `restored` cannot be rolled back to, or nothing (D-225): each refusal
// is told apart, and nothing is written. A version that is there but cannot
// be opened is no refusal but a failure of the store, in `failure`.
std::optional<std::string> refusal_of(const confstore::Store& store,
                                      const confstore::Version& active,
                                      confstore::VersionNumber restored,
                                      Status& failure) {
    if (restored == active.number) {
        return "version " + std::to_string(restored) +
               " is the active version: there is nothing to roll back";
    }
    const Result<confstore::Version> opened = store.open_version(restored);
    if (!opened.ok()) {
        if (opened.status().code() != StatusCode::NOT_FOUND) {
            failure = opened.status();
            return std::nullopt;
        }
        return "version " + std::to_string(restored) +
               " is not in the store: retention removed it with its tree, "
               "or it never existed";
    }
    // The whole configuration, not only the tag set: a change that only a
    // reload applies keeps `config_hash` and is rolled back.
    if (opened.value().meta.config_id == active.meta.config_id) {
        return "version " + std::to_string(restored) +
               " holds the same configuration (config_id) as the active "
               "version " +
               std::to_string(active.number) +
               ": there is nothing to roll back";
    }
    return std::nullopt;
}

// The tree of `restored` copied into `rechecked.tmp/` (0.18), or the exit
// code of what stopped it.
std::optional<int> copy_restored(const ConfigRequest& request,
                                 const Context& context,
                                 const confstore::Store& store,
                                 const confstore::StoreLock& lock,
                                 confstore::VersionNumber restored,
                                 std::ostream& out, std::ostream& err) {
    const Result<confstore::Version> version = store.open_version(restored);
    if (!version.ok()) {
        return fail(request, out, err, version.status());
    }
    const std::string name(confstore::TREE_DIR);
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd tree(::openat(version.value().dir.get(), name.c_str(), FLAGS));
    if (!tree.valid()) {
        return fail(request, out, err,
                    "the tree of version " + std::to_string(restored) +
                        " cannot be opened");
    }
    const Result<StageOutcome> copied =
        write_rechecked(context, store, lock, tree.get());
    if (!copied.ok()) {
        return fail(request, out, err, copied.status());
    }
    if (!copied.value().staged) {
        err << report_lines(copied.value().report);
        return fail(request, out, err,
                    "the tree of version " + std::to_string(restored) +
                        " is refused by the rules of stage 1: nothing was "
                        "committed");
    }
    return std::nullopt;
}

}  // namespace

int run_rollback(const ConfigRequest& request, const Context& context,
                 const confstore::Store& store,
                 const confstore::StoreLock& lock, std::ostream& out,
                 std::ostream& err) {
    const Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status().code() == StatusCode::NOT_FOUND
                   ? fail(request, out, err,
                          "no version is active: there is nothing to roll "
                          "back",
                          EXIT_REFUSED)
                   : fail(request, out, err, active.status());
    }
    const Result<std::vector<confstore::HistoryEntry>> history =
        confcommit::read_history_entries(store);
    if (!history.ok()) {
        return fail(request, out, err, history.status());
    }
    std::string refusal;
    std::string note;
    const std::optional<confstore::VersionNumber> restored = restored_version(
        request, history.value(), active.value(), refusal, note);
    if (!restored.has_value()) {
        return fail(request, out, err, refusal, EXIT_REFUSED);
    }
    if (!note.empty()) {
        err << "scadactl: " << note << "\n";
    }
    Status failure;
    if (const std::optional<std::string> refused =
            refusal_of(store, active.value(), *restored, failure);
        refused.has_value()) {
        return fail(request, out, err, *refused, EXIT_REFUSED);
    }
    if (!failure.ok()) {
        return fail(request, out, err, failure);
    }
    if (const std::optional<int> stopped =
            copy_restored(request, context, store, lock, *restored, out, err);
        stopped.has_value()) {
        static_cast<void>(remove_rechecked(context, store, lock));
        return *stopped;
    }
    const int code = run_commit(
        request, context, store, lock,
        CommitSource{
            .tree = context.store_root / confstore::RECHECKED_TMP,
            .origin = confstore::Origin::ROLLBACK,
            .allow_active_tree = false,
            .observe = true,
            .rollback_of = restored,
            .refused_at_boot = refused_at_boot(history.value(), *restored),
            .remove_rechecked = true},
        out, err);
    if (const Status removed = remove_rechecked(context, store, lock);
        !removed.ok()) {
        err << "scadactl: " << removed.message()
            << ": the next config command or boot removes rechecked.tmp/\n";
    }
    return code;
}

}  // namespace scada::confctl::detail
