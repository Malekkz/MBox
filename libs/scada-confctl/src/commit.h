#ifndef SCADA_CONFCTL_COMMIT_INTERNAL_H
#define SCADA_CONFCTL_COMMIT_INTERNAL_H

// The work of `scadactl config commit` with the store lock held, after
// recovery and an earlier apply were finished (commands.cpp). Decision
// D-210.

#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <iosfwd>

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

}  // namespace scada::confctl::detail

#endif  // SCADA_CONFCTL_COMMIT_INTERNAL_H
