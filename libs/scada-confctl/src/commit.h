#ifndef SCADA_CONFCTL_COMMIT_INTERNAL_H
#define SCADA_CONFCTL_COMMIT_INTERNAL_H

// The work of `scadactl config commit` with the store lock held, after
// recovery and an earlier apply were finished (commands.cpp). Decision
// D-210.

#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <filesystem>
#include <iosfwd>
#include <optional>

namespace scada::confctl::detail {

// Validates `staging/` into `versions/<n>.tmp`, runs stage 7 on it,
// releases the host lock, asks (unless --confirm) and takes the comment,
// copies `staging/` into its `tree/` checking its `config_id` against the
// validated one (B1), writes `meta.json`, commits it (`commit_prepared`)
// and observes the apply. Every way out before `active` moves removes
// `<n>.tmp`. Returns the exit code (commands.h).
[[nodiscard]] int run_commit(const ConfigRequest& request,
                             const Context& context,
                             const confstore::Store& store,
                             const confstore::StoreLock& lock,
                             std::ostream& out, std::ostream& err);

// What a commit takes as its tree, and how (13.2, 13.5; 0.16).
struct CommitSource {
    // The tree validated and committed: `staging/` for `config commit`, the
    // first-start tree for `--recover`, the active tree for an automatic
    // commit. The validation child reads it as `scada-check`.
    std::filesystem::path tree;
    confstore::Origin origin = confstore::Origin::COMMIT;
    // The explicit flag of an automatic commit (13.2, 0.16): the active tree
    // may be committed again; a manual commit of it is refused.
    bool allow_active_tree = false;
    // Whether the apply is observed: `--recover` waits for no report, and
    // exits 0 once `active` names the version (13).
    bool observe = true;
    // A rollback's restored version (origin ROLLBACK, 13.2; D-225).
    std::optional<confstore::VersionNumber> rollback_of;
    // A rollback of a version refused at boot: the `switch_back` entry's
    // boot, time and reason, said in the question (or on standard error
    // with --confirm) so that the operator knows (D-225).
    std::string refused_at_boot;
    // The tree is `rechecked.tmp/` (13.2, 0.18): removed once it is copied
    // into `<n>.tmp`, before `active` moves, so that `rechecked.tmp/`
    // present always means `active` has not moved (the systems review of
    // PR 279).
    bool remove_rechecked = false;
};

// As above, for `source`.
[[nodiscard]] int run_commit(const ConfigRequest& request,
                             const Context& context,
                             const confstore::Store& store,
                             const confstore::StoreLock& lock,
                             const CommitSource& source, std::ostream& out,
                             std::ostream& err);

// `scadactl config rollback` (13.2; D-225) with the store lock held, after
// recovery and an earlier apply were finished: the restored version (the
// request's, or the one active before the current one, `active_before`)
// checked, its tree copied into `rechecked.tmp/` (the validation child reads
// it as `scada-check`, 0.18), then committed from there as a commit is
// (origin `rollback`), and `rechecked.tmp/` removed. Refused with nothing
// written (EXIT_REFUSED) when the version is not in the store, is the active
// one, holds the active version's `config_hash`, or no version was active
// before the current one. Returns the exit code (commands.h).
[[nodiscard]] int run_rollback(const ConfigRequest& request,
                               const Context& context,
                               const confstore::Store& store,
                               const confstore::StoreLock& lock,
                               std::ostream& out, std::ostream& err);

}  // namespace scada::confctl::detail

#endif  // SCADA_CONFCTL_COMMIT_INTERNAL_H
