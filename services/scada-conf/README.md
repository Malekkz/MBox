# scada-conf

The configuration program of configuration schemas section 13: a thin
executable over `libscada-conf` and `libscada-confctl`. It is installed in
libexec (`usr/lib/scada/scada-conf`).

Its `main()` first puts its own thread under the normal scheduler
(SCHED_OTHER), whatever policy it was started with, in every mode. Where it
may not leave SCHED_IDLE, `--recover` and `--observe` run on under it and
log one WARNING, `conf-thread-policy-inherited` with THREAD `main`; the
validation child has no log (D-360).

## What it does

```
scada-conf --recover
scada-conf --observe
scada-conf --validate-child <process>=<uid> ...
```

- `--recover` (decision D-215): the boot oneshot ordered before every
  service. Under the store lock it finishes what a power cut or a kill left
  in the store (`.tmp` and `.del` entries, `not applied`, a switch back left
  `reverting` or `reverting_at_boot`), and in a store that never held a
  version it commits the installed tree, `/usr/share/scada/initial-tree/`,
  as version 1 (origin `initial`). It waits for no report.
- `--observe` (D-215): the boot oneshot ordered after `scada-tagd`. Under
  the store lock it records the apply `--recover` or a killed command left
  `started`, switches `active` back from a version `scada-tagd` refused at
  boot to the newest `applied` or `late` one (once per boot), commits the
  active tree again when a service uid or the expanded format changed
  (validated from a copy in `rechecked.tmp/`, its apply observed), and
  checks the active version again for each protocol whose driver changed.
  The first step that ends with a status other than 0 ends it.
  The uid check looks up each service user at boot, so the users must be
  in local databases (`/etc/passwd`, as `systemd-sysusers` writes them):
  a name-service lookup that fails or waits on the network makes
  `--observe` fail (status 1, or its start timeout) and be restarted until
  the network answers.
- `--validate-child` (D-205): the validation child of 13.1. `scada-conf`
  starts it as `scada-check`, with the staged tree as descriptor 3. It runs
  stages 1 to 6, writes its framed stream to standard output, and exits 0
  (accepted), 1 (refused) or 2 (it could not run, with a line on standard
  error).

Any other use exits 2 with the usage text. `main()` only checks the mode
and calls `scada::confctl::run_recover_on_unit`,
`scada::confctl::run_observe_on_unit` or
`scada::conf::validation_child_main`.

### Exit statuses of the oneshots

| Status | `--recover` | `--observe` | Restarted |
|---|---|---|---|
| 0 | done | done, a result recorded (`incomplete` included) | no |
| 1 | a store it cannot read, a first-start tree refused | its own failure (the store, the lock, memory) | `--observe` only |
| 2 | | a driver update refuses the active version | no |
| 3 | | a version `scada-tagd` refused, and no version to go back to | no |
| 4 | | an automatic commit refused, or committed and its apply failed (switched back): either way `active` stays as it is | no |
| 5 | | a switch back whose history entry could not be written: nothing moved | no |

### Journal records

Each oneshot logs every step as `scada-conf`. A record that a query must
find carries a fixed `MESSAGE_ID`:

| `MESSAGE_ID` | Level | When |
|---|---|---|
| `a16d6d33329840be98b5f8ec075a89e5` | ERROR | a driver update refuses the active version (exit 2); fields `VERSION`, `PROTOCOLS` |
| `5a5208374bdf4d59914ce9f859a25ef5` | ERROR | no version to switch back to: none that was applied and not refused at boot remains (exit 3); field `VERSION` |
| `718cd677c17e4f8b873e1410afe74b1a` | ERROR | an automatic commit for a changed uid or format refused, or its version failed to apply and was switched back, as the message says (exit 4); field `VERSION` (the version `active` stays on) |
| `4cb197dc273d4ce4ac1d28088cc2eb1d` | ERROR | the automatic commit for changed generated tags alone refused, or failed to apply and switched back, or the active tree refused by this build when looked at for its generated tags (exit 4; D-271); field `VERSION` |
| `740672cba29e4319899d2f9e53f78864` | NOTICE | an automatic commit made, for a changed uid, format or generated tags as its message says; field `VERSION` (the new version) |
| `20d125a5651447138527d907a8f59ac5` | ERROR | a switch back not recorded, nothing moved (exit 5); fields `VERSION`, `TARGET` |
| `851bbf980c9a4abdb267f7bf61d5bf51` | NOTICE | a switch back at boot done; fields `VERSION`, `TARGET` |
| `814b9548b7254c62b404d948816d609f` | ERROR | the first commit refused (`--recover` exits 1) |

For example: `journalctl MESSAGE_ID=5a5208374bdf4d59914ce9f859a25ef5`.

## How to run it

Not by hand. Its units run the oneshots at boot (D-219):

- `scada-conf-recover.service` runs `--recover`, once per boot: the target
  the services hang off pulls it in (`WantedBy=multi-user.target`), and
  every service is ordered after it with `After=` only (the unit template),
  so that a service's restart never starts it again. It stays
  `active (exited)` once it has succeeded. It is not restarted; its start
  timeout is 880 s.
- `scada-conf-observe.service` runs `--observe`, with `Wants=` and
  `After=` on `scada-tagd.service`. Exit 1, a crash or a kill is restarted
  after 5 s; 2 to 5 are not (`RestartPreventExitStatus=2 3 4 5`). Five
  failed starts in 10 min leave it failed (`StartLimitIntervalSec=600`,
  `StartLimitBurst=5`). Its start timeout is 1060 s.

Both run as root with `NoNewPrivileges=yes`, `ProtectSystem=strict` with
`ReadWritePaths=/var/lib/scada/conf /run/scada`, and seven capabilities.
They have no private `/run` and no PID namespace of their own (13.1,
D-203). They are generated from `deploy/systemd/scada-conf-*.service.in`,
with the path of this executable. The start timeouts are
`scada::confctl::boot_times()`: the store lock, the host lock of the checks
before each run of the validation child or the checks, the limits of those
runs, the observations, and 60 s for the copy and its syncs; a unit test
holds each file to it. `--recover` commits the tree the package installs in
`/usr/share/scada/initial-tree/` (from `deploy/initial-tree/`) at a unit's
first start, with the uid of every process of 12.2, whose users
`deploy/sysusers.d/scada-processes.conf` creates.

`validate_in_child` (libscada-conf) runs `--validate-child`.

## How to test it

```
ctest --preset dev -R 'scada-confctl|scada-conf-validation-child'
ctest --preset perf -R 'scada-conf-validation-child-memory'
```

The oneshots' logic is tested in `libscada-confctl` (`BootObserve.*`,
`BootProcess.*`), the latter with the real validation child and checkers;
the installed first-start tree in
`BootProcess.TheTreeThePackageInstallsIsCommittedAtTheFirstStart`. The units
are checked by `ctest --preset dev -R '^install-'` (their lines, and
`systemd-analyze verify`) and by `BootTimes.*` (their start timeouts).
