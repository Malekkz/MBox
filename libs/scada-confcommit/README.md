# libscada-confcommit

Writes the version store of the configuration (configuration schemas
contract 13.2, 13.4, 13.5): a commit's steps 1 to 3, the history, the switch
of `active`, retention, and the part of start-time recovery that needs no
service (`scada-conf --recover`). Decision D-196.

## What it does

- `writer.h`:
  - `commit_prepared` commits a version its caller wrote into
    `versions/<n>.tmp` (the validation child's files, the tree and
    `meta.json`; D-210): it checks that `<n>.tmp` holds exactly what a commit
    writes, each entry the store owner's, unlinked elsewhere and never a
    link, gives each entry 13.2's owner and mode as it goes without writing
    its bytes again, checks that the tree's `config_id` is `meta.json`'s and
    that there is a comment; then renames it, writes its `started` history entry before the
    link moves, and switches `active`. It runs no recovery: the caller
    recovers before it makes `<n>.tmp`;
  - `make_prepared` makes the caller's `versions/<n>.tmp`, private until
    `commit_prepared` settles it, and `discard_prepared` removes it when
    the caller gives up before the commit (`scadactl config commit`);
  - `commit` writes a version from bytes in memory into `<n>.tmp`, then
    runs `commit_prepared` on it, so both take one path through steps 2
    and 3;
  - `append_history` and `has_result` keep the history;
  - `write_apply` and `switch_active` are the two atomic writes of step 3;
  - `apply_retention` and `remove_version` remove old versions by way of
    `<n>.del`; a removal is bounded by its entries (1,000,000), not their
    depth, so recovery always clears a `.tmp` or `.del`;
  - `recover` finishes what a power cut, a kill or a failed command left,
    from `versions/` and from the history, and, after a boot, empties `check/`
    of what stage 7's checks left when their process died; `commit` runs it
    first, `commit_prepared` never does;
  - `record_apply_result` records an apply's result, the history's entry
    first, then `apply.json`; `switch_back` moves `active` back after a
    refused G2 through `reverting` (13.5), which `recover` finishes after a
    cut;
  - `switch_back_at_boot` moves `active` back at boot from a version
    `scada-tagd` refused to the newest `applied` or `late` one
    (configuration schemas 0.16, 13.5; D-215): `apply.json`
    `reverting_at_boot`, the `switch_back` history entry, `active`, then
    `switched_back`. A failed entry moves nothing and writes `apply.json`
    back; `recover` finishes a cut after the first write, and
    `switched_back_in_boot` keeps it to once per boot;
  - `read_tree` reads a version's tree back for a rollback;
  - `remove_root_entry` removes an entry of the store's root, such as the
    old staged tree that `scadactl config stage` leaves in `staging.tmp/`
    (0.15, D-208), which `recover` also removes.
- `observe.h`: the observer of the apply (13.5 R3 and G5, 13.6; D-210).
  `observe_apply` reads what the services report for up to 30 s through a
  `ReportSource`, decides `applied`, `late`, `failed` or `incomplete`, switches
  `active` back after a refused G2 of a restart, and records the result;
  `finish_earlier_apply` does the same for an apply an earlier command left
  `started`. The reports come from the tag database through
  `libscada-confcommit-tag` on a unit, and from a fake in the tests.
- `refused.h`: `scada-tagd`'s refusal record when it has no generation to
  keep (13.5), taken only if every check holds.
- `file_ops.h`: the calls that change the disk, behind an interface, so
  that the tests stop a commit or a recovery after any one of them.
- It writes what it is given and checks its form, not its configuration:
  the caller validates the tree with `libscada-conf` (D-190).
- Every function takes the store lock (`libscada-confstore`, D-195).
- Not here: staging (libscada-confctl, D-208), the automatic commits
  (102e), and the commands (`scadactl config`).

## Interfaces

- Public headers in `include/scada/confcommit/`, namespace
  `scada::confcommit`.
- Links `libscada-confstore` (and through it `libscada-common`).
- Configuration schemas contract 13 (version 0.10).

## How to use it

Link the CMake target `scada::confcommit`, with the store lock held:

```cpp
#include "scada/confcommit/writer.h"

auto outcome = scada::confcommit::commit(store, lock, request, owner);
if (!outcome.ok()) { /* APPLY_IN_PROGRESS, or left to recovery */ }
if (!outcome.value().durable) { /* switched; durability unknown */ }
```

## How to test it

```
ctest --preset dev -R scada-confcommit
```

The unit test builds stores in temporary directories and needs no root. The
power-cut tests (`scada-confcommit-power-cut-test`,
`scada-confcommit-rotation-test`, `scada-confcommit-boot-switch-power-cut-test`)
stop a commit, a prepared commit, a recovery, a history rotation, retention
and a switch back at boot after each of their calls.
`scada-confcommit-root-test` (`sudo ctest --preset root`) gives an entry of
a prepared version another owner, which `commit_prepared` refuses.
