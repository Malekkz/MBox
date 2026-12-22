# libscada-tagd

The service `scada-tagd` as a library (reference section 5): it creates the
tag database from the tag-set definition and watches the liveness of every
process. The executable in `services/scada-tagd` only calls it.

## What it does

- Takes the tag set from the version store (configuration schemas 13.5,
  decision D-227): `ActiveFollower` (`src/active_follower.h`) opens the
  version `active` names once, through libscada-confstore's read-only
  reader, and the `tag-set.json` in it is read through that directory and
  checked against the version's `config_hash`. With no `active` it waits,
  feeding the watchdog, without readiness. With `--tag-set` it reads that
  file instead (the temporary JSON format of phase 1, see
  `libs/scada-tag/README.md`) and follows no store.
  The file's text is freed once it is parsed, and the parsed set once the
  generation is started; the loop keeps neither (decision D-172).
- Starts the generation through `scada::tag::GenerationHost`: reuses the
  current one if the tag set is unchanged, otherwise creates the next one
  and switches `current` to it.
- Reports readiness to the service manager once the generation exists, or
  once a refused tag set is recorded in `refused.json` (`src/refused_record.h`)
  with no generation to keep; the record is removed before every build.
- Built from the store, writes the version's `config_id` with
  `config_state` 1 through `GenerationHost::set_config` (D-232), and from
  the main loop follows `active` (`src/active_watch.h`, a copy of
  libscada-driver's D-222 watch, and a look every 5 s): a version with the
  generation's `config_hash` is reported at once; another tag set is a
  generation change by `GenerationHost::change` (D-228): the new generation
  and its `config_id` with `config_state` 1, or, if it is refused or fails,
  the old generation kept and the new `config_id` with `config_state` 2.
- In one loop, every `heartbeat_check_ms` (250 ms by default): writes the
  heartbeat of `proc.tagd`, sets and clears the `down` flag of every
  process, removes entries that do not belong in the generation directory
  and logs every change. The same loop feeds the watchdog four times in its
  interval. A hung loop therefore stops the heartbeat and the watchdog
  together.
- From the same loop, retained values (contract, section 12; decision
  D-45): the tags marked `retain` are read with the sequence-lock read, and
  the file `<owner>.bin` in the retain directory is written when a value
  changed, at most every `--retain-interval-ms`, at the next check for a
  `retain_now` tag. A file is written again only after K checks, K =
  max(1, floor((1000 ms - 200 ms) / P) - 1) for a check period P (2 at the
  default 250 ms, so at most every 500 ms and 120 times a minute for a tag
  that flaps), so that a `retain_now` change is on disk within 1 s while a
  write takes at most 200 ms and no check runs longer than its period; a
  later one logs `retain_now change reached the disk late` (decision D-62).
  A wait of the loop that another signal interrupts is waited again, so a
  check never comes early. The files are written by a thread of their own, so that
  a slow `fsync` does not hold up the heartbeat; the removal of old files
  and its directory `fsync` run there too. A record read consistently that
  is BAD, written by the owner (no NOT_INIT), removes the tag from the
  file; one that is NOT_INIT (not written yet, for example after a failed
  restore) leaves the value on file, as does one that cannot be read
  consistently (mid-write). No FINAL file is
  written over newer values: not for an owner that has a ready `tags`
  region in a newer generation, nor one whose file is already FINAL for a
  newer generation.
- Retired generations (contract, section 11.3): every generation in the base
  directory other than the current one is watched, also after a restart.
  Once the process of an owner has left one (its state is not RUNNING, or it
  no longer holds the lock of its `proc` region), that owner's values there
  are written to its file marked FINAL, which its attach to the new
  generation waits for. Once every owner is done and no `proc` region is
  locked, the generation is removed. After 30 s it is removed anyway; the
  values of a process still attached are written, but not marked FINAL. A
  generation that cannot be removed is tried for at most 60 s after it
  retired, then logged as abandoned and left to the next boot. When it
  removes or abandons one, it logs per queue the records the consumer did
  not take (decision D-54; see the log records below).
- Once no generation is retired, an owner that has no region yet gets, in
  its own file, the values of its tags that moved to it from the files of
  their former owners (decision D-59), so that it restores them when it
  attaches late. Then, once every owner has its file, files of owners the
  tag set no longer has are removed.
- On `SIGTERM` or `SIGINT`: writes the retained values that changed,
  waiting for the writer at most 5 s, marks itself as stopping and exits
  with code 0. The generation stays, so that the other services keep
  running. If the writer is still busy after 5 s (a hung `fsync`), it logs
  `values unsaved at exit` at ERROR, flushes the log and exits at once with
  code 3, without joining the writer (decision D-59). The file is safe: the
  old or the new one survives, and the next start removes the temporary
  file. The writer thread keeps the lock of the base directory while it is
  in the kernel, so a restarted `scada-tagd` cannot become a second writer.
  The worst case of a stop is 12 s: a stop during the 5-s wait of the
  start for its finished generations, the 5-s bound of the stop, 2 s for
  the log; the unit allows 15 s.
- A write stuck in the kernel (an `fsync` of failing storage) keeps the
  process after `_Exit` as a zombie until the thread leaves the kernel. It
  keeps the lock of the base directory, `SIGKILL` of systemd does not end
  it, a restart fails on the lock and `Restart=on-failure` runs into the
  start limit, so `scada-tagd` stays down after the storage recovers. The
  stuck process cannot become a second writer. Recovery: repair the
  storage, then `systemctl reset-failed scada-tagd.service` and
  `systemctl start scada-tagd.service`. A process stuck in the kernel in
  state D can never be reaped: systemd never sees the exit code 3, and only
  a reboot clears it.
- `retain files not all read for moved tags` stays until the look
  succeeds. With more than 1,023 other owners' files it never does: remove
  from the retain directory the files of owners that are in no tag set any
  more (`<owner>.bin` for an owner no `tag-set.json` lists); a damaged file
  that is logged as `retain file ignored` blocks it too and is removed the
  same way.
- The alive file (contract 1.2, section 12; decision D-171): `.alive` in
  the retain directory holds, for each process, the clocks at the start of
  the last check that found it alive with its `tags` regions ready (in
  the current generation, or in a retired one it is still in), and
  TRIPPED while a region of one of its owners holds a value restored BAD
  under an age bound; a TRIPPED entry keeps its stamp. It is written at the
  first check, every 60 s while an entry moved, and at a clean stop after
  the owner files; nothing is stamped at the switch to a new generation.
  The writer thread takes it only when no retain file waits; a write still
  hung when a stop reaches its 5 s bound is logged as `alive file unsaved
  at exit`. The entries found at start are carried until their
  process is seen. A failed write is logged once and tried again 60 s
  later; it is never fatal.
- The clock at start (contract 1.2, section 3.4): at the first start in a
  boot, with the clock not synchronised, `scada-tagd` waits for it before
  it opens a generation, at most `--clock-wait-ms` (30,000 ms by default,
  at most 60,000), looking every 100 ms; then it goes on (a value with an
  age bound from another boot is restored BAD and stays on file). A start
  that finds a generation in the base directory does not wait. SIGTERM or
  SIGINT ends the wait, and it exits with 0. The clock counts as
  synchronised when `adjtimex` clears STA_UNSYNC, which the time client
  does only with `rtcsync`. The drop-in `start.conf` gives the unit
  `TimeoutStartSec=90s`.
- The age of a retained value across a reboot needs `adjtimex(2)` (the
  `@clock` system-call set of systemd). A unit with `ProtectClock=yes` or
  `SystemCallFilter=~@clock` would make every such age unknown, or end the
  process with `SIGSYS`; neither may be set for `scada-tagd`.

It does not touch the shared memory itself; that is in `libscada-tag`.

## Log records

Component `scada-tagd`. To the journal under a service manager, otherwise to
the standard error stream.

| Message | Level | Fields |
| --- | --- | --- |
| `generation created`, `generation reused` | NOTICE | `GENERATION` |
| A note of the start, for example `gen-3 is not reused: the tag set changed` or `gen-2 was removed` | NOTICE | |
| `process down` | WARNING | `PROCESS`, `REASON`: `region missing`, `not running` or `heartbeat stale` |
| `process up` | NOTICE | `PROCESS` |
| `process not attached` | INFO, once for each process, only at the first check of a new generation: the process has no usable region yet | `PROCESS` |
| `process restarted` | WARNING if a life came and went between two checks, else NOTICE. Never rate limited | `PROCESS`, `RESTARTS` (lives since the previous sample), `RESTARTS_UNSEEN` (of those, the lives no check saw as down and up), `STARTS_TOTAL` (since the region was created; wraps) |
| `heartbeat late` | WARNING, at most once per process in 10 s; growth in between is summed into the next record. Readers saw the process down for a moment, also when no check fell into it. The figures are reported by the process itself and are a lower bound; a hung process records nothing | `PROCESS`, `LATE_BEATS` (since the previous record of this process), `LATE_BEATS_TOTAL` (since the region was created; wraps), `LONGEST_GAP_MS` (ms), `LAST_LATE_MONO_US` (µs, CLOCK_MONOTONIC, as journald's `__MONOTONIC_TIMESTAMP`), `CHECKS` (checks the record sums) |
| `heartbeat late before this check` | INFO, once, at the first look at a region that holds late heartbeats already | as `heartbeat late` |
| `queue broken` | WARNING, once when a queue's cursor and `write_seq` become a pair out of range (contract 9.2). The queue refuses posts and delivers nothing until the next generation | `QUEUE`, `CURSOR`, `WRITE_SEQ`, `CAPACITY`, `REASON`: `replaced` (the consumer found the queue file replaced) or `out of range` |
| `queue no longer broken` | NOTICE, once | `QUEUE`, `CURSOR`, `WRITE_SEQ`, `CAPACITY` |
| `queue file missing` | WARNING, once, when an events or command queue has had no usable file at two checks in a row while its producer was up | `QUEUE` |
| `queue file found again` | NOTICE, once | `QUEUE` |
| `queue file created anew; audit records may be lost` (events queue), `queue file created anew; records may be lost` (other queues) | WARNING, once, when the file under a queue's name is another one than at the previous check (contract 9.3, D-49). The records of the old file from the consumer's cursor to its last `write_seq` are lost unless the consumer still holds the old file | `QUEUE`, `BASE_SEQ` (or `none`), `OLD_WRITE_SEQ`, `CURSOR`, `LOST_AT_MOST`, `LOST_IDS` (`[from, to)`), `REASON` |
| `queue write_seq fell; ids may repeat` | ERROR, once for each fall: a queue's `write_seq` is below the value of the previous check in the same file (damage or a second producer, contract 3.3; D-51) | `QUEUE`, `OLD_WRITE_SEQ`, `WRITE_SEQ` |
| `the kernel offers sleep states; the unit must not suspend` | INFO, once at start, when `/sys/power/state` is not empty (contract 3.4). Expected on most kernels, also with sleep disabled | `STATES` |
| `the system was suspended since boot`, `the system was suspended` | WARNING, at start and when it happens: `CLOCK_BOOTTIME` ran ahead of `CLOCK_MONOTONIC` | `SUSPENDED_MS`, a lower bound, rounded up to whole ms |
| `removed an entry that does not belong in the generation directory` | WARNING | `ENTRY` |
| `cannot remove an entry that does not belong in the generation directory` | ERROR, once for each entry | `ENTRY` |
| `cannot start the tag database` and other errors of the start | CRITICAL | `STATUS`, `DETAIL` |
| `retained values written` | DEBUG | `OWNER`, `VALUES` |
| `retained values written after the owner left a retired generation` | INFO | `OWNER`, `VALUES` |
| `retain file ignored` | WARNING, once for each file: it failed its checks | `SUBJECT` (the file; outside input), `DETAIL` |
| `retain file not written` | WARNING, once until a write succeeds: a retain file, or the directory after removals, could not be written | `SUBJECT` (owner, or `retain directory`), `DETAIL` |
| `retain writer did not finish within its bound` | ERROR: a wait for the writer thread reached 5 s | `SUBJECT` (`retain writer`), `DETAIL` |
| `values unsaved at exit` | ERROR, once at the stop when values of owners are not on disk; when the writer is still busy (exit with code 3), `SUBJECT` is the owner whose file is being written | `SUBJECT`, `DETAIL`, `UNSAVED_COUNT`, `UNSAVED_OWNERS` (as many names as fit, then `...`), `KEPT_WRITTEN_TIME_NS` (the `written_time_ns` of the file of `SUBJECT` that stays, as `scada-tagd` last wrote or read it, not read at the stop; it is the oldest stamp of its values, which can be older than the write; `none` if none is known; `-` if no file was being written) |
| `the retain directory is not usable` | CRITICAL, at the start, which then fails | `DIRECTORY`, `STATUS`, `DETAIL` |
| `retain files not all read for moved tags` | ERROR, once per start: the retain directory could not be listed, or holds more than 1,023 other owners' files, so the values of tags that moved to an owner that has not attached cannot all be found. Files of owners that are gone are kept, and it is tried again at every check | `SUBJECT`, `DETAIL` |
| `retain values not watched` | ERROR, at a check (or the stop's flush) at which more retain watches have failed for want of memory since the start than at the last such record, or more could not be kept for a retry (D-262, D-277). Values written in a generation whose watch is not made yet reach the retain files only once it is. Not repeated while the counts stay; a restart starts them at 0 | `FAILURES_TOTAL`, `LOST_TOTAL` (both since the start), `GENERATION` (the current one) |
| `retain_now change reached the disk late` | WARNING, once per owner until a later change is on disk within 1 s: from the check before the one that saw a `retain_now` change to the end of the write that carried it took more than 1,000 ms. Causes: a slow write (with the writes queued before it, more than the 200 ms budget), or a check that came late or ran long. At risk: a power loss in that time restores the mode or control authority from before the change. A write that hangs in `fsync` is reported only when it ends (D-62) | `SUBJECT` (owner), `DETAIL` (the time) |
| `retained value ambiguous` | WARNING, once per tag and generation: the value of a tag that moved to an owner that has not attached was taken where the retain files held it differently and none was provably later than every other (TD 12, D-279). The own file's value was kept, or without one the most recently written file's. Check the setpoint once | `SUBJECT` (owner), `TAG`, `KEPT_VALUE` and `OTHER_VALUE` (`<value> from <file>`), `KEPT_STAMP` and `OTHER_STAMP` (`written_time_ns/written_boottime_ns/boot_id/clock_synced`) |
| `alive file not written` | WARNING, once until a write succeeds: the alive file could not be written; tried again 60 s later (D-171) | `SUBJECT` (`.alive`), `DETAIL` (with the failures since start) |
| `clock synchronised` | NOTICE, at the start: the clock came within the wait (contract 3.4) | `WAITED_MS` |
| `clock not synchronised at start` | WARNING, at the start: the wait for the clock ran out; values with an age bound from another boot restore BAD (contract 3.4) | `WAITED_MS`, `DETAIL` |
| `removed the retain file of an owner that is gone` | NOTICE | `FILE` |
| `retired generation removed` | NOTICE | `GENERATION` |
| `retired generation removed after the timeout, with processes still attached` | WARNING | `GENERATION` |
| `process still attached to a retired generation` | WARNING, before such a removal at the 30-s timeout | `GENERATION`, `PROCESS` (`<name> (pid <pid>)`) |
| `cannot remove a retired generation` | ERROR, once | `GENERATION` |
| `audit records left unconsumed in a removed generation` (an events queue), `records left unconsumed in a removed generation` (a request or result queue) | WARNING, once for each such queue when a retired generation is removed or abandoned (decision D-54). Records a post accepted that the consumer never took; for an events queue, actions whose records the journal lacks. After the 30-s timeout a consumer may still have been draining, so `RECORDS` is then an upper bound | `GENERATION`, `QUEUE`, `RECORDS` (a count, or `unknown` when the queue file or the consumer's cursor cannot be read, the pair is not valid, or the generation was abandoned; a generation whose header cannot be read gives one record, `audit records ...`, with `QUEUE` and `RECORDS` `unknown`), and for a count `FIRST_SEQ` and `END_SEQ`: the positions `[FIRST_SEQ, END_SEQ)` not taken, an event's `seq` and the low part of a request id |
| `process attached to a generation of another layout version` | CRITICAL, once per process and generation when a check first finds it (#234, D-300): the process holds the lock on its `proc` region in a generation whose header has another layout version. `scada-tagd` cannot set such a generation RETIRING, so the process keeps running its outputs there until it is stopped. The upgrade or rollback skipped its required step: stop every scada unit before replacing the files (`docs/install.md`, "Upgrade or roll back"). Until then its outputs are out of reach of the new generation's commands and control-lost rule. Restart the unit of every reported process, `scada-<PROCESS>.service`, `scada-control` included: a normal stop and start, after which it runs the installed build | `GENERATION`, `LAYOUT_VERSION` (of that generation), `PROCESS` |
| `stopped on request` | NOTICE | |

### Message IDs

The liveness and retain records carry a fixed journald `MESSAGE_ID` as their
last field (decisions D-47, D-59, D-171), so that they can be found without matching
the text:

| Message | `MESSAGE_ID` |
| --- | --- |
| `process down` | `51ad850aac4848fab6eade0000eaa868` |
| `process up` | `3e293a9e793b4fa08fafb02b5f16ae7f` |
| `process restarted` | `f35dfeb8e8124cc88b219cabf6947b00` |
| `process not attached` | `0f57ce3d6dbc4891abd0e55e240f04f9` |
| `the tag set of the active version is refused; the generation is kept` | `0f17a441e3574a45914be43960941ea8` |
| `the generation change failed; the generation is kept` | `42bd877293a343c29d82226082247f73` |
| `the wait for a usable version keeps failing` (WARNING; REASON, COUNT, FIRST_TIME_US; D-321) | `99d2384f23364e82ae6d33159def3a0e` |
| `the wait for a usable version no longer fails` (NOTICE; OUTCOME, COUNT, FIRST_TIME_US; D-321) | `7df8c54b3af3485d9c8cbcea748ebb35` |
| `audit records left unconsumed in a removed generation`, `records left unconsumed in a removed generation` | `42c8e35948cb467eb6d894d3bb0476a8` |
| `heartbeat late` | `31aad0d613b645d39a83e7978c4531ec` |
| `heartbeat late before this check` | `c4de2438d3574ca38f45771de9254e3a` |
| `retain file ignored` | `586ec48106f748609721eef8957c56d5` |
| `retain file not written` | `974151cda6fa452a998a576b2bb09bce` |
| `the retain directory is not usable` | `8df1e064b8464d59ad5fa42e9a3070e4` |
| `process still attached to a retired generation` | `349b6814c6cc4a2fafa5d3d1af16e7a7` |
| `retain writer did not finish within its bound` | `0031dfe3391142b0b9fa995b07115e10` |
| `values unsaved at exit` | `7cf5c1c8535f44f6a297db538666d7a3` |
| `retain files not all read for moved tags` | `624f9b58ba224d5eadd528279c0f8e7d` |
| `retain_now change reached the disk late` | `51a87b54784a4a21bd45dfb59069996d` |
| `retained value ambiguous` | `59fc92b9ab9645b7b0613eee3691750c` |
| `alive file not written` | `b406f73171184aa6891491ba8e1be9dc` |
| `clock not synchronised at start` | `06d76e7575f84222a2addbc95ee1fae9` |
| `alive file unsaved at exit` | `fcf967a2b58d48e0a0b13081e9dc43a8` |
| `queue file created anew; audit records may be lost`, `queue file created anew; records may be lost` | `330f9ce1bb0547c098562d406ce2f774` |
| `queue write_seq fell; ids may repeat` | `d673f795274a49d1882153ae03003b15` |
| `regions refused` | `e3a42dfe0ca849f693b22534e2a7115e` |
| `retain values not watched` | `253e2367744040eb8f46df84279d8a96` |
| `process attached to a generation of another layout version` | `e884dc873bdd4145a04eff5acdaebb72` |
| `retired generation kept` | `c904688c80344b119a18f2c4202cee04` |
| `kept generation removed` | `23e7b6a172ca49b5877e4acc84ddcf98` |

```
journalctl MESSAGE_ID=31aad0d613b645d39a83e7978c4531ec -o verbose
```

- The IDs and fields are a provisional diagnostic input for the alarm service
  of a later phase, which is expected to read `scada_proc_status` or system
  tags instead. They are not an authority: any local process can write a
  journal record with the same fields.
- When the journal does not take a datagram, the record goes to the standard
  error stream as one line; the ID and the fields are then text in the
  message, not journal fields.
- journald limits records per unit (default 10,000 in 30 s; the unit template
  sets no `LogRateLimit*`) and drops beyond it while the sender sees success.
  The 10 s limit of `heartbeat late` keeps `scada-tagd` below it;
  `LATE_BEATS_TOTAL` lets a reader see records that were lost.

`regions refused` (WARNING, D-271) is logged at a check that finds more
regions of other processes it cannot map than the check before (tag database
3.3): NOW, and GENERATION, KIND (`SCADA_REGION_*`), INDEX, ERRNO, REGION (the
file name, such as `proc.io`) and PROCESS (the process that writes it) of
one of them. The regions are the `proc` regions the liveness check probes, the queue
regions it watches and the `tags` regions the retain keeper reads, in the
current and the retired generations; each counts once. The same count is the
tag `sys.proc.tagd.regions_refused`, written at the first check and when it
changes. A refused `proc` region counts as missing: its process stays or goes
down, as for an absent region.

`retain values not watched` (ERROR, D-277) is logged at a check at which
more retain watches have failed for want of memory since the start than at
the last such record, or more could not be kept for a retry (tag database
11.3, step 4; D-262): FAILURES_TOTAL and LOST_TOTAL, the two counts since
the start, and GENERATION, the current generation. Values written in a
generation whose watch is not made yet reach the retain files only once it
is; the record is not repeated while the counts stay, and a restart starts
them at 0.

A new generation starts with every other process down. The first check logs
`process not attached` for each process that has no region yet. Each process
is logged `process up` once it has attached and is up, also when that happens
before the first check. A reused generation keeps what the previous
`scada-tagd` recorded and logs only changes from it.

## Interfaces

- Contract: `docs/contracts/tag-database.md`, version 2.1 (layout version 2,
  D-200), sections 3, 3.4,
  5, 9.2, 9.5, 10, 11.1, 11.3 and 12; decisions D-27, D-36, D-38, D-46,
  D-47, D-49, D-51, D-53, D-54, D-59 and D-171 in
  `docs/decisions.md`.
- Public header: `include/scada/tagd/tagd.h`, namespace `scada::tagd`:
  `run(args, out, err)` is the whole command.
- Uses `libscada-tag` (`generation_host.h`, `tag_set_json.h`),
  `libscada-confstore` (the read-only side: `store.h`, `records.h`),
  `libscada-service` (readiness, watchdog) and `libscada-common` (log). It
  never links libscada-conf, libscada-confctl, libscada-confcommit or
  libscada-confcommit-tag (the link checks of D-190, D-208, D-210).
- Files: the version store `/var/lib/scada/conf` (read only), the refusal
  record `/run/scada/tagd/refused.json`, and the tag database under
  `/dev/shm/scada`.

## How to use it

Link the CMake target `scada::tagd`:

```cmake
scada_add_executable(scada-tagd SOURCES src/main.cpp DEPENDS scada::tagd)
```

```cpp
#include "scada/tagd/tagd.h"

return scada::tagd::run(args, std::cout, std::cerr);
```

## How to test it

```
ctest --preset dev -R scada-tagd
```

- `scada-tagd-unit-test`: the command line and the errors found before the
  service starts (`tests/tagd_test.cpp`), the rate limit of `heartbeat late`
  (`tests/late_log_test.cpp`), and every liveness record with its ID and
  fields, sent to a datagram socket that stands in for the journal
  (`tests/report_log_test.cpp`).
- `scada-tagd-integration-test`
  (`tests/integration/tagd_integration_test.cpp`): the running service; see
  `services/scada-tagd/README.md`.
- The generation, reuse, liveness and sweep logic is tested in
  `libs/scada-tag/tests/generation_host_test.cpp`.
- `scada-tagd-memory-perf-test` (`tests/perf/tagd_memory_perf_test.cpp`,
  `ctest --preset perf`): the private memory of the running service on the
  largest tag set it can start stays below 300 MiB (decision D-172).
