# libscada-confctl

The work of `scadactl config ...` (configuration schemas contract 13, 13.1,
13.2, 13.4, 13.5; decisions D-208, D-210): staging an operator's tree,
validating it with stage 7, committing it, rolling back to an older tree and
printing the history (D-225). Phase 2's
form: root only, the work done in the command itself, no service (owner
decision 1 on #102).

## What it does

- `commands.h`: the entry of every config command, `run_config`. In order:
  1. C-1: a caller that is not root, or a set-user-id start, is refused
     with exit 2 before anything is opened;
  2. the store lock, with its 60 s wait, naming its holder past it;
  3. recovery of what an earlier command or a power cut left
     (`confcommit::recover`), then an apply an earlier command left
     `started`, observed again for 30 s and recorded
     (`confcommit::finish_earlier_apply`, D-210); a Ctrl-C, SIGTERM or SIGHUP
     meanwhile records `incomplete` at once and stops the command
     (`interrupt.h`), and an `incomplete` result is told in plain words;
  4. the command, and its report as text or `--json`.

  `config_help` is the help text, with the lock times computed from the
  limits of the build (`lock_times`).
- `flows.h`:
  - `stage_tree` reads the operator's tree with stage 1's rules (hard links
    refused too), refuses it whole on any error, writes it into
    `staging.tmp/` with 13.2's owner and modes, exchanges it with `staging/`
    (`renameat2` `RENAME_EXCHANGE`) and removes the old tree. A power cut
    leaves the old or the new staged tree, never none.
  - `validate_staged` runs the validation child on `staging/` into a
    private directory below `/var/tmp` (fixed, never from TMPDIR; checked,
    and removed through descriptors, named on standard error if it cannot be), then stage 7's checks on the expanded
    files it wrote, one at a time.
- `commit.h` and `src/commit.cpp`: `config commit` (D-210). The child
  validates into `versions/<n>.tmp`, stage 7 checks it, the host lock goes
  before the question (for a restart it names each output the commit
  removes, with its `on_shutdown` in the active version's fail-safe table,
  read from the active and new expanded files one at a time) (`prompt.h`: only when standard input and output are
  terminals, `y`/`yes`, 5 min), the comment is taken, `staging/` is copied
  into `tree/` as stage 1's second pass digests it and its `config_id`
  compared with the validated one (B1), `meta.json` is written, then
  `confcommit::commit_prepared` and `observe_apply`, from the rename, with
  the tree's `generation_change_limit`. Every way out before `active` moves
  removes `<n>.tmp`. Exit 0 applied or late, 1 failed or refused, 2 refused
  before any work, 3 incomplete (`EXIT_INCOMPLETE`), also when the apply of
  a commit that stands could not be observed.
- `boot.h` and `src/boot.cpp`: the boot oneshots (configuration schemas
  13, 0.16; D-215). `run_recover` recovers the store after a boot and, in a
  store that never held a version, commits the installed tree
  (`Context::initial_tree`) as version 1, not observed. `run_observe`
  recovers as a command does, records an apply left `started` "after
  restart", switches back at boot a version `scada-tagd` refused (once per
  boot, to the newest `applied` or `late` version), and checks the active
  version again for each protocol whose driver changed. The exit statuses
  (0 to 5) and the `MESSAGE_ID`s are in `boot.h` and
  `services/scada-conf/README.md`. The commit path takes a `CommitSource`
  (the tree, the origin, the explicit flag past "nothing to commit", and
  whether the apply is observed); `config commit` passes `staging/`.
- `src/rollback.cpp`: `config rollback` (D-225). The version to restore is
  the one given, or `active_before` from the history; the refusals (no
  active version, no default target, the active version, a version not in
  the store, the active `config_id`) are checked before anything is
  written. The restored `tree/` is copied into `rechecked.tmp/` (13.2,
  0.18) and committed from there through the commit path, origin
  `rollback` with `rollback_of`, its comment taken as a commit's, the
  question naming a boot refusal of the restored version, observed.
  `rechecked.tmp/` is removed once its copy is in `<n>.tmp`, before
  `active` moves (`CommitSource::remove_rechecked`, for `--observe`'s
  automatic commits too), and on every other way out.
- `history.h`: `history_text` and `history_json` format the history newest
  first; `active_before` gives a rollback's default target. `config history`
  reads both history files under the store lock
  (`confcommit::read_history_entries`), releases it, then formats; it runs
  no recovery and writes nothing.
- `locks.h`: the host lock of the children only with the store lock held,
  so the order of the two locks never reverses.
- `context.h`: what a command needs (the store, the install tree, the
  users, the waits, the source of an apply's reports, the prompter, the
  author's name from the user database); `UnitContext` on the unit, a
  test's own otherwise.
  `setups` is the one place that sets `allow_test_build` (false in every
  build, D-203).
- `caller.h`: the credentials, read from the kernel, and C-1.

## Interfaces

- Public headers in `include/scada/confctl/`, namespace `scada::confctl`.
- Links libscada-conf, libscada-confcommit, libscada-confcommit-tag,
  libscada-confchild and libscada-confstore. Linked by `scadactl` (later also `scada-conf`);
  `scada-tagd` and libscada-driver must never link it (the link checks).
- Configuration schemas contract 13 (version 0.18).

## How to use it

```cpp
#include "scada/confctl/commands.h"

const int code = scada::confctl::run_config_on_unit(
    {.command = scada::confctl::ConfigCommand::VALIDATE}, std::cout,
    std::cerr);
```

## How to test it

```
ctest --preset unit -R scada-confctl          # C-1, the help text, staging, power cuts, commit's and rollback's refusals, history
ctest --preset integration -R scada-confctl   # validate, commit, rollback and the boot oneshots with real children
```

Run as root (`sudo ctest --preset integration -R scada-confctl`), the
integration test's children run as nobody, as they would as `scada-check`.

The integration test copies `scada-conf` and the test checker (as each
driver) into a temporary install tree and is built only without a
sanitizer, as the validation child's real-child tests are (D-205).

`scada-confctl-modbus-300-test` is the phase 2 acceptance "invalid
configuration is rejected with file and line" (reference 18.2; #108,
D-337): the tree of the 300-device test (`scada/test/modbus_300_tree.h`,
configuration schemas 14) validated and committed with `scada-conf` and the
real `scada-drv-modbus` as the stage 7 check, accepted as it is, and
refused with exactly the file, line and code of each fault put into it.
