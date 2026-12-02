# libscada-confctl

The work of `scadactl config ...` (configuration schemas contract 13, 13.1,
13.2; decision D-208): staging an operator's tree and validating it with
stage 7. The commit comes with the second part of slice 102d. Phase 2's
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
     (`confcommit::finish_earlier_apply`, D-210); a Ctrl-C or SIGTERM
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
- `locks.h`: the host lock of the children only with the store lock held,
  so the order of the two locks never reverses.
- `context.h`: what a command needs (the store, the install tree, the
  users, the waits, the source of an apply's reports); `UnitContext` on the
  unit, a test's own otherwise.
  `setups` is the one place that sets `allow_test_build` (false in every
  build, D-203).
- `caller.h`: the credentials, read from the kernel, and C-1.

## Interfaces

- Public headers in `include/scada/confctl/`, namespace `scada::confctl`.
- Links libscada-conf, libscada-confcommit, libscada-confcommit-tag,
  libscada-confchild and libscada-confstore. Linked by `scadactl` (later also `scada-conf`);
  `scada-tagd` and libscada-driver must never link it (the link checks).
- Configuration schemas contract 13 (version 0.15).

## How to use it

```cpp
#include "scada/confctl/commands.h"

const int code = scada::confctl::run_config_on_unit(
    {.command = scada::confctl::ConfigCommand::VALIDATE}, std::cout,
    std::cerr);
```

## How to test it

```
ctest --preset unit -R scada-confctl          # C-1, the help text, staging, power cuts
ctest --preset integration -R scada-confctl   # validate with real children
```

Run as root (`sudo ctest --preset integration -R scada-confctl`), the
integration test's children run as nobody, as they would as `scada-check`.

The integration test copies `scada-conf` and the test checker (as each
driver) into a temporary install tree and is built only without a
sanitizer, as the validation child's real-child tests are (D-205).
