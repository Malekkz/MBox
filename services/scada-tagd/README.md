# scada-tagd

The tag database daemon (reference section 5): a thin executable over
`libscada-tagd`. Every other service depends on it (reference 3.3).

Its `main()` first puts its own thread under the normal scheduler
(SCHED_OTHER), whatever policy the process was started with, before any
thread exists. Where it may not leave SCHED_IDLE it runs on under it and
logs one WARNING, `tagd-thread-policy-inherited` with THREAD `main` (D-360).

## What it does

- Creates the shared-memory tag database from the tag set of the version
  store's `active` version (configuration schemas 13.5; decision D-227): the
  generation directory, the `header` region and the link `current`. It then
  writes that version's `config_id` with `config_state` 1 to
  `sys.proc.tagd.config_id` and `sys.proc.tagd.config_state`.
- Follows `active` (an inotify watch of the store and a look every 5 s): a
  version with the same tag set (a reload, or a switch back) is reported at
  once. A new tag set builds the next generation while the old one runs
  (decision D-228): `current` moves to it, the old one is retired, and its
  processes move over (tag database contract 11.3).
- If the tag set of `active` cannot be built and there is no generation, it
  writes `refused.json` to `/run/scada/tagd` for `scada-conf`, reports
  readiness and waits for the next version (13.5).
- Reuses the current generation when the tag set is unchanged, so that a
  restart of `scada-tagd` does not disturb the other services.
- Checks every `heartbeat_check_ms` (250 ms by default) which processes are
  down, sets and clears their `down` flag, and logs every change. The first
  check of a new generation also logs each process that has not attached.
- Removes from the generation directory what the header does not list or
  what belongs to the wrong user.
- Exit codes: 0 stopped on request (`SIGTERM`, `SIGINT`), 1 error, 2 wrong
  arguments, 3 stopped with retained values possibly unsaved.

### With no `active` version, or one that cannot be read

With no `active` yet, `scada-tagd` logs `no active configuration; waiting`
with the store's path, reports readiness with the status `No active
configuration; waiting for one`, feeds its watchdog and waits in-process,
looking at the store on each change and every 5 s (D-321, which revises
D-227). `scada-conf-recover.service` makes the first commit before
`scada-tagd` starts, so this happens only with a broken store. The services
do not take readiness for a generation: they wait for one themselves. To
recover, make a version active: run `scada-conf --recover` (it commits the
installed first-start tree when the store has none, 13.5), or stage and
commit a tree with `scadactl config stage` and `scadactl config commit`.

A store whose `active` or version cannot be read (a damaged link or
`meta.json`), and a `tag-set.json` that cannot be read (an I/O or permission
error, not a regular file), are waited on the same way (D-321): the first
failure is logged once, readiness is reported with the problem as the
status, and the store is read again every 5 s, so `scada-tagd` recovers by
itself once it can be read. While it lasts, `the wait for a usable version
keeps failing` (WARNING, with REASON, COUNT and FIRST_TIME_US) is logged 10
min after the first failure and every 10 min after; `the wait for a usable
version no longer fails` (NOTICE, with OUTCOME `built`, `refused` or
`no_active`, COUNT and FIRST_TIME_US) when it ends, if a WARNING was logged.
An unreadable `tag-set.json` is no refusal: no `refused.json` is written, so
`scada-conf --observe` records the apply `incomplete`, not `failed`.

Like every service, `scada-tagd` is restarted 5 s after a failure, and
stays failed after five failed starts in 10 min until `systemctl
reset-failed scada-tagd` (D-321, `docs/install.md`). A wait never counts
against that limit: it is not a failed start.

### A new tag set while it runs

A version with another tag set (another `config_hash`) is a generation
change (13.5 G2, D-228). `scada-tagd` checks the tag set, builds the next
generation beside the running one and only then switches `current`, logging
`generation changed`. If the tag set does not build, or the change fails for
a fault of the unit (a full file system, say), the running generation is
kept and runs on: `scada-tagd` logs why (journald `MESSAGE_ID`s in
`libs/scada-tagd/README.md`) and reports the new `config_id` with
`config_state` 2, and `scada-conf` switches `active` back. A fault of the
unit at start still ends `scada-tagd` with code 1.

Tag database conformance test 21 runs this end to end (D-266, D-293): a
commit that changes the tag set, with the real `scada-drv-modbus` of two
channels attached and polling `scada-modbus-sim`, ends `applied` within the
5 s of `generation_change_limit`
(`EndToEndChange.Conformance21ACommitOfANewTagSetCompletesWithin5s`, as root,
in a network namespace of its own).

`main()` only converts the arguments and calls `scada::tagd::run`. The
details are in `libs/scada-tagd/README.md`.

## How to run it

```
build/dev/services/scada-tagd/scada-tagd [--store <directory> | --tag-set <file>]
    [--base-dir <directory>] [--run-dir <directory>]
    [--retain-dir <directory>] [--retain-interval-ms <ms>] [--clock-wait-ms <ms>]
build/dev/services/scada-tagd/scada-tagd --help
```

The installed unit runs `scada-tagd --store /var/lib/scada/conf`
(configuration schemas 13.5, D-227).

| Option | Default | Meaning |
| --- | --- | --- |
| `--store <directory>` | `/var/lib/scada/conf` | The version store of `scada-conf` (configuration schemas contract 13.2). The tag set is the `tag-set.json` of the version `active` names, read through that version's directory opened once; its hash must equal the version's `config_hash`, and it must hold a process named `tagd` whose `uid` is the user `scada-tagd` runs as. |
| `--tag-set <file>` | none | A tag-set file to build from instead of the store, for hand use and tests: no store is followed, no `config_id` reported and no refusal recorded. Not with `--store`. |
| `--run-dir <directory>` | `/run/scada/tagd` | Where `refused.json` is written. It must exist; tmpfiles makes it at boot (`d /run/scada/tagd 0750 scada-tagd scada -`). |
| `--base-dir <directory>` | `/dev/shm/scada` | The directory of the tag database. It must exist, be owned by the user `scada-tagd` runs as, and have mode `2750`. |
| `--retain-dir <directory>` | `/var/lib/scada/retain` | The directory of the retained values. It must exist, be owned by the user `scada-tagd` runs as, and have mode `2750`; `scada-tagd` does not create it. |
| `--retain-interval-ms <ms>` | `5000` | The shortest time between two writes of the retain file of one owner, 100 to 3,600,000 ms. A change of a `retain_now` tag is written at the next liveness check. |
| `--clock-wait-ms <ms>` | `30000` | At the first start in a boot, with the clock not synchronised, the longest wait for it before the generation is opened, 0 to 60,000 ms; 0: no wait. SIGTERM or SIGINT ends the wait, and the program exits with 0 (tag database contract 1.2, section 3.4). The time client must set `rtcsync`, or the clock never counts as synchronised. |

Installed, it runs as `scada-tagd.service`: a notify service under the user
`scada-tagd`, member of the group `scada`, with a watchdog interval of 10 s
and no capability. `/dev/shm/scada` is created at boot from
`usr/lib/tmpfiles.d/scada-tagd.conf`, which also gives
`/var/lib/scada/retain` its owner and mode; the drop-in
`scada-tagd.service.d/retain.conf` lets the service write that directory.
The drop-in `scada-tagd.service.d/start.conf` sets `TimeoutStartSec=90s`,
room for the wait for the clock at the first start in a boot.
The drop-in `scada-tagd.service.d/stop.conf` sets `TimeoutStopSec=15s` and
`KillMode=mixed`: at a stop `scada-tagd` waits at most 5 s for the retain
file being written, then exits with code 3 if it is still not on disk
(decision D-59). Exit codes: 0 stopped on request, 1 error, 2 wrong
arguments, 3 stopped with retained values possibly unsaved.
See `docs/install.md`, step 7.

To try it without installing, as any user:

```
mkdir -m 2750 /tmp/scada-base
cat > /tmp/tag-set.json <<END
{"format": 1,
 "processes": [{"name": "tagd", "uid": $(id -u)}],
 "owners": [], "queues": [], "tags": []}
END
build/dev/services/scada-tagd/scada-tagd --tag-set /tmp/tag-set.json --base-dir /tmp/scada-base --retain-dir /tmp/scada-retain
```

## How to test it

```
ctest --preset dev -R scada-tagd-integration-test
```

The integration test (`tests/integration/tagd_integration_test.cpp`) starts
the real executable on a base directory in the temporary directory of the
machine. A `NotifyListener` (`libscada-service`) stands in for systemd, and
the helper `scada-tag-test-peer` (`libs/scada-tag/tests/peer`) stands in for
another service: it attaches through the C interface of `libscada-tag` and
writes its heartbeat. The
`env` utility must be on `PATH`. It checks:

- readiness after the generation exists, watchdog feeding, the stop on
  `SIGTERM`, and the modes of what was created;
- conformance test 5, the part of `scada-tagd`: a process killed with
  `SIGKILL` is logged as down (`heartbeat stale`) and, restarted, as up;
- conformance test 6, the part of `scada-tagd`: a process that stops cleanly
  is logged as down (`not running`);
- a heartbeat that comes later than the timeout is logged as
  `heartbeat late` (issue #42, D-36);
- conformance test 20: after a restart with the same tag set the generation
  is reused, no file is replaced, and the helper is never logged as down;
- attach with real processes: a process creates its regions with mode
  `0640` and the sweep leaves them alone; conformance test 7: an owner
  killed in the middle of a write repairs its region when it is restarted;
  conformance test 10: a second process of the same name is refused; without
  a generation a process cannot attach;
- a changed tag set gives the next generation; a second instance and a base
  directory with the wrong mode are refused.
