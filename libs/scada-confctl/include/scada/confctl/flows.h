#ifndef SCADA_CONFCTL_FLOWS_H
#define SCADA_CONFCTL_FLOWS_H

// The work of `scadactl config stage` and `scadactl config validate`
// (configuration schemas 13.1, 13.2), with the store lock held. The commands
// (commands.h) take the lock and run recovery first. Decision D-208.

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/confctl/context.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace scada::confctl {

// What a stage did.
struct StageOutcome {
    // The operator's tree passed stage 1's rules and replaced `staging/`.
    bool staged = false;
    // Stage 1's diagnostics (CF-101, CF-103, CF-113); nothing was copied if
    // there is an error.
    conf::Report report;
    std::size_t files = 0;
    std::uint64_t bytes = 0;
};

// Copies the tree below the directory `source` (the operator's, opened by
// the caller O_DIRECTORY | O_NOFOLLOW) into `staging/` (13.2, 0.15):
// 1. it reads the whole tree with stage 1's rules and refuses a hard link
//    too, before a byte is written; any error refuses it, with nothing
//    written;
// 2. it writes the tree into `staging.tmp/`: each directory made and set to
//    owner root, group `staging_group`, mode 2750; each file made, given
//    that owner and group and mode 0640 before it is written, written,
//    `fsync`ed and closed; then each directory `fsync`ed, deepest first;
// 3. it exchanges `staging.tmp` and `staging` (renameat2 RENAME_EXCHANGE;
//    a plain rename if nothing was staged yet) and `fsync`s the store's
//    root, so a power cut leaves the old or the new `staging/`, never none;
// 4. it removes the old tree, now `staging.tmp`.
// A `staging.tmp` left by an earlier stage is removed first. An error is a
// failure to read or write; what it left is a `staging.tmp` that the next
// command removes, and `staging/` as it was.
[[nodiscard]] Result<StageOutcome> stage_tree(const Context& context,
                                              const confstore::Store& store,
                                              const confstore::StoreLock& lock,
                                              int source);

// The copy of the tree open on `tree` (the active version's `tree/`) that an
// automatic commit validates (13.2, 0.16): read with the rules of `stage`
// (hard links refused, stage 1's bounds; a refusal writes nothing and is in
// the outcome's report), written below the store's `rechecked.tmp/` with
// the owner and modes of `staging/`, each set before a byte is written. A
// leftover `rechecked.tmp/` is removed first and never used. `staging/`
// and `staging.tmp/` are not touched.
[[nodiscard]] Result<StageOutcome> write_rechecked(
    const Context& context, const confstore::Store& store,
    const confstore::StoreLock& lock, int tree);

// Removes `rechecked.tmp/` with what it holds; done if there is none.
[[nodiscard]] Status remove_rechecked(const Context& context,
                                      const confstore::Store& store,
                                      const confstore::StoreLock& lock);

// What a validation found.
struct ValidateOutcome {
    // The child's report with stage 7's diagnostics added, or CF-1012.
    conf::Report report;
    // The tree passed every stage: the child accepted it and stage 7 added
    // no error.
    bool accepted = false;
    // Root's `config_id` of `staging/`; the tag set's `config_hash` when
    // the child accepted it.
    std::string config_id;
    std::string config_hash;
    // The child's standard error and the last check's, for the log.
    std::string child_errors;
    std::string check_errors;
};

// Validates `staging/` in the validation child (13.1) and runs stage 7's
// checks on the expanded files it wrote, in a private directory removed
// afterwards: nothing is written in the store but what the checks write in
// `check/`. Takes the host lock under `lock` for both, and releases it.
// NOT_FOUND if nothing is staged; an error is root's own failure (a lock, a
// lookup, a file).
[[nodiscard]] Result<ValidateOutcome> validate_staged(
    const Context& context, const confstore::Store& store,
    const confstore::StoreLock& lock);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_FLOWS_H
