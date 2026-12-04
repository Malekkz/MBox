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
#include <string>
#include <vector>

namespace scada::confctl::detail {

namespace {

// The version to restore: the request's, or the one active before the
// current one. A message, and nothing, when there is none.
std::optional<confstore::VersionNumber> restored_version(
    const ConfigRequest& request, const confstore::Store& store,
    confstore::VersionNumber active, std::string& refusal, Status& failure) {
    if (request.version.has_value()) {
        return request.version;
    }
    const Result<std::vector<confstore::HistoryEntry>> history =
        confcommit::read_history_entries(store);
    if (!history.ok()) {
        failure = history.status();
        return std::nullopt;
    }
    const std::optional<confstore::VersionNumber> before =
        active_before(history.value(), active);
    if (!before.has_value()) {
        refusal = "no version was active before version " +
                  std::to_string(active) +
                  " in the history: name the version to restore";
    }
    return before;
}

// Why `restored` cannot be rolled back to, or nothing (D-225): each refusal
// is told apart, and nothing is written.
std::optional<std::string> refusal_of(const confstore::Store& store,
                                      const confstore::Version& active,
                                      confstore::VersionNumber restored) {
    if (restored == active.number) {
        return "version " + std::to_string(restored) +
               " is the active version: there is nothing to roll back";
    }
    const Result<confstore::Version> opened = store.open_version(restored);
    if (!opened.ok()) {
        return "version " + std::to_string(restored) +
               " is not in the store: retention removed it with its tree, "
               "or it never existed";
    }
    if (opened.value().meta.config_hash == active.meta.config_hash) {
        return "version " + std::to_string(restored) +
               " holds the same configuration as the active version " +
               std::to_string(active.number) +
               ": there is nothing to roll "
               "back";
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
    std::string refusal;
    Status failure;
    const std::optional<confstore::VersionNumber> restored = restored_version(
        request, store, active.value().number, refusal, failure);
    if (!failure.ok()) {
        return fail(request, out, err, failure);
    }
    if (!restored.has_value()) {
        return fail(request, out, err, refusal, EXIT_REFUSED);
    }
    if (const std::optional<std::string> refused =
            refusal_of(store, active.value(), *restored);
        refused.has_value()) {
        return fail(request, out, err, *refused, EXIT_REFUSED);
    }
    if (const std::optional<int> stopped =
            copy_restored(request, context, store, lock, *restored, out, err);
        stopped.has_value()) {
        static_cast<void>(remove_rechecked(context, store, lock));
        return *stopped;
    }
    ConfigRequest rollback = request;
    if (!rollback.comment.has_value()) {
        rollback.comment = "rollback to version " + std::to_string(*restored);
    }
    const int code = run_commit(
        rollback, context, store, lock,
        CommitSource{.tree = context.store_root / confstore::RECHECKED_TMP,
                     .origin = confstore::Origin::ROLLBACK,
                     .allow_active_tree = false,
                     .observe = true,
                     .rollback_of = restored},
        out, err);
    if (const Status removed = remove_rechecked(context, store, lock);
        !removed.ok()) {
        err << "scadactl: " << removed.message()
            << ": the next config command or boot removes rechecked.tmp/\n";
    }
    return code;
}

}  // namespace scada::confctl::detail
